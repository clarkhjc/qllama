#include "chat/LlamaChat.h"

#include <climits>

#include <algorithm>
#include <cctype>
#include <chrono>
#include <cstdio>
#include <cstdlib>
#include <cstring>
#include <fstream>
#include <mutex>

static std::string decodeError(int32_t code) {
    switch (code) {
        case 1:  return "上下文不足：提示词 token 数超过 n_ctx，请调大“上下文”参数";
        case 2:  return "解码被中止";
        case -1: return "非法的输入 batch";
        default: return "llama_decode 失败（错误码 " + std::to_string(code) + "）";
    }
}

namespace {

// Polled by llama.cpp inside decode: aborts the long-running prompt decoding/image encoding when the user stops or closes the window
bool abortOnStop(void * data) {
    return static_cast<const std::atomic_bool *>(data)->load(std::memory_order_relaxed);
}

// Registers the abort callback during chat(); every return path clears it in the destructor
struct AbortCallbackGuard {
    AbortCallbackGuard(llama_context * ctx, const std::atomic_bool & stopFlag) : m_ctx(ctx) {
        llama_set_abort_callback(m_ctx, abortOnStop, const_cast<std::atomic_bool *>(&stopFlag));
    }
    ~AbortCallbackGuard() {
        llama_set_abort_callback(m_ctx, nullptr, nullptr);
    }
    llama_context * m_ctx;
};

// Progress callback for llama_model_load_from_file: returning false aborts loading immediately
bool continueLoad(float, void * userData) {
    const auto * stop = static_cast<const std::atomic_bool *>(userData);
    return !stop || !stop->load(std::memory_order_relaxed);
}

bool fileExists(const std::string & path) {
    std::ifstream f(path, std::ios::binary);
    return f.good() && f.peek() != std::char_traits<char>::eof();
}

} // namespace

LlamaChat::~LlamaChat() {
    unload();
}

bool LlamaChat::load(const std::string & modelPath, const ChatOptions & opts, std::string & err,
                     const std::atomic_bool * stopFlag) {
    unload();

    if (stopFlag && stopFlag->load(std::memory_order_relaxed)) {
        err = "模型加载已取消";
        return false;
    }

    {
        std::ifstream f(modelPath, std::ios::binary);
        if (!f.good()) {
            err = "模型文件不存在或不可读：" + modelPath;
            return false;
        }
    }
    if (!opts.mmprojPath.empty()) {
        std::ifstream f(opts.mmprojPath, std::ios::binary);
        if (!f.good()) {
            err = "mmproj 文件不存在或不可读：" + opts.mmprojPath;
            return false;
        }
    }

    // Global backend initialization, only once (see Logging.cpp for llama log routing)
    static std::once_flag backendInit;
    std::call_once(backendInit, [] { llama_backend_init(); });

    llama_model_params mparams = llama_model_default_params();
    mparams.n_gpu_layers = opts.n_gpu_layers; // -1 = offload all layers to GPU (Metal), 0 = CPU only
    if (stopFlag) {
        // Loading a large model can take tens of seconds; abort via the progress callback when the window closes / stop is clicked
        mparams.progress_callback = continueLoad;
        mparams.progress_callback_user_data = const_cast<std::atomic_bool *>(stopFlag);
    }

    m_model = llama_model_load_from_file(modelPath.c_str(), mparams);
    if (!m_model) {
        if (stopFlag && stopFlag->load(std::memory_order_relaxed)) {
            err = "模型加载已取消";
            return false;
        }
        err = "模型加载失败：" + modelPath + "\n（详细原因请查看终端输出的 llama.cpp 日志）";
        return false;
    }

    if (stopFlag && stopFlag->load(std::memory_order_relaxed)) {
        unload();
        err = "模型加载已取消";
        return false;
    }

    llama_context_params cparams = llama_context_default_params();
    cparams.n_ctx   = opts.n_ctx;
    cparams.n_batch = opts.n_batch;
    if (opts.n_threads > 0) {
        cparams.n_threads       = opts.n_threads;
        cparams.n_threads_batch = opts.n_threads;
    }

    m_ctx = llama_init_from_model(m_model, cparams);
    if (!m_ctx) {
        err = "上下文初始化失败（可能是 n_ctx 过大导致内存不足）";
        llama_model_free(m_model);
        m_model = nullptr;
        return false;
    }

    m_nBatch = llama_n_batch(m_ctx);
    m_nCtx   = llama_n_ctx(m_ctx);

    if (stopFlag && stopFlag->load(std::memory_order_relaxed)) {
        unload();
        err = "模型加载已取消";
        return false;
    }

    // Multimodal projection model (optional): once loaded, images can be sent
    if (!opts.mmprojPath.empty()) {
        // Backend registration is handled by llama_backend_init(); no need to call ggml_backend_load_all()

        mtmd_context_params mtmdParams = mtmd_context_params_default();
        mtmdParams.print_timings = false;
        // Vision models with non-causal attention require the whole image to be decoded in a single ubatch
        const mtmd_memory_usage mem = mtmd_get_memory_usage(opts.mmprojPath.c_str(), mtmdParams);
        const int n_ubatch = (int) llama_n_ubatch(m_ctx);
        if (mem.use_non_causal && mem.image_max_tokens > n_ubatch) {
            mtmdParams.image_max_tokens = n_ubatch;
            mtmdParams.image_min_tokens = std::min(mtmdParams.image_min_tokens, n_ubatch);
        }

        m_mtmd.reset(mtmd_init_from_file(opts.mmprojPath.c_str(), m_model, mtmdParams));
        if (!m_mtmd) {
            err = "mmproj（多模态投影）加载失败：" + opts.mmprojPath
                + "\n（该投影模型可能与此 llama.cpp 版本或主模型不匹配）";
            unload();
            return false;
        }
    }

    if (stopFlag && stopFlag->load(std::memory_order_relaxed)) {
        unload();
        err = "模型加载已取消";
        return false;
    }

    // Chat template: read from the model's GGUF metadata (works for Gemma / Qwen / Llama, etc.)
    m_tmpls = common_chat_templates_init(m_model, "", "", "");
    if (!m_tmpls) {
        err = "模型缺少聊天模板（chat template），无法进行对话";
        unload();
        return false;
    }

    if (stopFlag && stopFlag->load(std::memory_order_relaxed)) {
        unload();
        err = "模型加载已取消";
        return false;
    }
    return true;
}

void LlamaChat::unload() {
    m_mtmd.reset();
    m_tmpls.reset();
    m_kvSize = 0;
    m_nCtx = 0;
    m_kvHasMedia = false;
    m_decodedText.clear();
    m_decodedTokens.clear();
    if (m_ctx) {
        llama_free(m_ctx);
        m_ctx = nullptr;
    }
    if (m_model) {
        llama_model_free(m_model);
        m_model = nullptr;
    }
}

std::string LlamaChat::modelDesc() const {
    if (!m_model) {
        return {};
    }
    char buf[256];
    const int32_t n = llama_model_desc(m_model, buf, sizeof(buf));
    if (n <= 0) {
        return "未知模型";
    }
    return std::string(buf, (size_t) n);
}

bool LlamaChat::renderPrompt(const std::vector<ChatMessage> & history,
                             const ChatOptions & opts,
                             std::string & promptOut,
                             std::string & err,
                             bool skipEmpty,
                             bool withGenPrompt) const {
    std::vector<common_chat_msg> msgs;
    msgs.reserve(history.size());
    for (const auto & m : history) {
        if (skipEmpty && m.content.empty()) {
            continue; // Empty messages (e.g., the model ended directly with EOS) do not participate in template rendering
        }
        common_chat_msg msg;
        msg.role    = m.role;
        msg.content = m.content;
        msgs.push_back(std::move(msg));
    }
    if (msgs.empty()) {
        err = "对话内容为空";
        return false;
    }

    common_chat_templates_inputs inputs;
    inputs.messages             = std::move(msgs);
    inputs.enable_thinking      = opts.enable_thinking;
    inputs.add_generation_prompt = withGenPrompt;

    const common_chat_params cparams = common_chat_templates_apply(m_tmpls.get(), inputs);
    promptOut = cparams.prompt.str();

    // Debug: with QLLAMA_DEBUG_PROMPT=1, print the prompts rendered by both methods to help diagnose template issues
    if (getenv("QLLAMA_DEBUG_PROMPT")) {
        fprintf(stderr, "\n===== Prompt (common_chat_templates) =====\n%s\n===== End =====\n", promptOut.c_str());

        std::vector<llama_chat_message> cmsgs;
        for (const auto & m : history) {
            if (!m.content.empty()) {
                cmsgs.push_back({m.role.c_str(), m.content.c_str()});
            }
        }
        std::string buf(promptOut.size() * 2 + 256, '\0');
        int32_t n = llama_chat_apply_template(
            llama_model_chat_template(m_model, nullptr), cmsgs.data(), cmsgs.size(), true,
            buf.data(), (int32_t) buf.size());
        if (n < 0) {
            buf.resize((size_t) -n + 1);
            n = llama_chat_apply_template(
                llama_model_chat_template(m_model, nullptr), cmsgs.data(), cmsgs.size(), true,
                buf.data(), (int32_t) buf.size());
        }
        fprintf(stderr, "\n===== Prompt (llama_chat_apply_template) =====\n%s\n===== End =====\n",
                n >= 0 ? buf.c_str() : "(渲染失败)");
    }
    return true;
}

bool LlamaChat::chat(const std::vector<ChatMessage> & history,
                     const ChatOptions & opts,
                     const std::function<void(const std::string &)> & onPiece,
                     const std::atomic_bool & stopFlag,
                     ChatResult & result,
                     std::string & err,
                     const std::function<void(size_t, size_t)> & onContext) {
    if (!isLoaded()) {
        err = "模型尚未加载";
        return false;
    }

    // Allow prompt decoding/image encoding to respond promptly to a stop or window close as well
    // (the generation loop has its own per-token check)
    AbortCallbackGuard abortGuard(m_ctx, stopFlag);

    // Images are only supported in the last message (the message newly sent in this turn)
    const bool lastMsgHasImages = !history.empty() && !history.back().imagePaths.empty();

    const llama_vocab * vocab = llama_model_get_vocab(m_model);

    // 1. Render the chat template; when the context is exceeded, trim the oldest messages by turn (automatic sliding window).
    //    Always keep the system prompt and the last message; after trimming, the KV prefix no longer matches, so a full recompute runs automatically.
    std::vector<ChatMessage> effective = history;
    const std::string mediaMarker = mtmd_default_marker();

    // Historical image paths may become invalid if the user moves/deletes files. In the old implementation, a single historical image
    // that could not be read failed the whole turn (even text-only sends); here we degrade gracefully for messages not from this turn:
    // drop the <__media__> markers of missing images so the conversation can continue.
    // Missing images in the new message of this turn (the last one) are still treated as an error and reported to the user by the main window.
    for (size_t i = 0; i < effective.size(); i++) {
        ChatMessage & m = effective[i];
        if (m.imagePaths.empty()) {
            continue;
        }
        const bool isCurrent = (i + 1 == effective.size());
        std::vector<std::string> kept;
        kept.reserve(m.imagePaths.size());
        size_t dropped = 0;
        for (const std::string & path : m.imagePaths) {
            if (fileExists(path)) {
                kept.push_back(path);
            } else if (isCurrent) {
                err = "图片加载失败：" + path;
                return false;
            } else {
                dropped++;
                result.missing_images++;
            }
        }
        for (size_t d = 0; d < dropped; d++) {
            const size_t pos = m.content.find(mediaMarker);
            if (pos == std::string::npos) {
                break;
            }
            m.content.erase(pos, mediaMarker.size());
        }
        m.imagePaths = std::move(kept);
    }

    std::string prompt;
    int32_t omitted = 0;
    auto countPromptTokens = [&](const std::string & p) -> int32_t {
        std::vector<llama_token> tmp(p.size() + 16);
        int32_t n = llama_tokenize(vocab, p.c_str(), (int32_t) p.size(), tmp.data(),
                                   (int32_t) tmp.size(), false, true);
        if (n < 0) {
            tmp.resize((size_t) -n);
            n = llama_tokenize(vocab, p.c_str(), (int32_t) p.size(), tmp.data(),
                               (int32_t) tmp.size(), false, true);
        }
        if (n < 0) {
            return INT32_MAX / 2;
        }
        int32_t total = n + (llama_vocab_get_add_bos(vocab) ? 1 : 0);
        // The image token count depends on the projection model; reserve a conservative value to avoid decode failure from underestimation
        const std::string marker = mtmd_default_marker();
        size_t markers = 0;
        for (size_t pos = 0; (pos = p.find(marker, pos)) != std::string::npos; pos += marker.size()) {
            markers++;
        }
        total += (int32_t) markers * 1280;
        return total;
    };
    if (!renderPrompt(effective, opts, prompt, err)) {
        return false;
    }
    if (m_nCtx > 0) {
        const int32_t cap = (int32_t) m_nCtx;
        const int32_t reserve = std::min<int32_t>(
            opts.n_predict > 0 ? opts.n_predict : 512,
            std::max<int32_t>(512, cap / 8));
        const int32_t budget = cap - reserve;
        int32_t estimate = countPromptTokens(prompt);
        if (estimate > budget && opts.auto_trim) {
            while (estimate > budget) {
                const size_t start = (!effective.empty() && effective.front().role == "system") ? 1 : 0;
                if (effective.size() <= start + 1) {
                    break; // Only the system prompt + the last message remain
                }
                // Trim by complete turns: the user message and the assistant reply that follows
                size_t removeCount = 1;
                if (start + 1 < effective.size() - 1 && effective[start + 1].role == "assistant") {
                    removeCount = 2;
                }
                if (start + removeCount >= effective.size()) {
                    break;
                }
                effective.erase(effective.begin() + (long) start,
                                effective.begin() + (long) (start + removeCount));
                omitted += (int32_t) removeCount;
                if (!renderPrompt(effective, opts, prompt, err)) {
                    return false;
                }
                estimate = countPromptTokens(prompt);
            }
        }
        if (!opts.auto_trim && estimate > budget) {
            err = "上下文已满：提示词约 " + std::to_string(estimate) + " token，可用约 "
                  + std::to_string(budget) + " token。请清空对话、调大「上下文」，"
                  "或在配置中开启「上下文满时自动省略较早消息」。";
            return false;
        }
        if (estimate > cap - 16) {
            err = "上下文不足：提示词约 " + std::to_string(estimate) + " token，容量 "
                  + std::to_string(cap) + " token。请清空对话或调大「上下文」。";
            return false;
        }
    }
    result.omitted_messages = omitted;
    if (omitted > 0) {
        fprintf(stderr, "[context trim] omitted %d older messages to fit the context\n", omitted);
    }

    // 2. Incremental reuse for long conversations:
    //    The text prefix is used to quickly determine newly added messages; the text-only path then performs an exact prefix comparison using actual token IDs.
    //    A text mismatch (e.g., edited system prompt, cleared conversation) triggers a full recompute; on tokenization divergence, keep only the
    //    common prefix, avoiding discarding all reusable KV just because the model chose a non-canonical tokenization.
    bool reuse = !m_kvHasMedia
                 && !m_decodedText.empty()
                 && prompt.size() >= m_decodedText.size()
                 && prompt.compare(0, m_decodedText.size(), m_decodedText) == 0;
    std::string suffix = reuse ? prompt.substr(m_decodedText.size()) : prompt;

    if (getenv("QLLAMA_DEBUG_PROMPT") && !m_kvHasMedia && !reuse && !m_decodedText.empty()) {
        size_t i = 0;
        const size_t n = std::min(m_decodedText.size(), prompt.size());
        while (i < n && m_decodedText[i] == prompt[i]) {
            i++;
        }
        const size_t from = i > 24 ? i - 24 : 0;
        fprintf(stderr, "[KV reuse mismatch @ %zu/%zu] decoded: ...%s...\n", i, m_decodedText.size(),
                m_decodedText.substr(from, 48).c_str());
        fprintf(stderr, "[KV reuse mismatch @ %zu/%zu] new prompt: ...%s...\n", i, prompt.size(),
                prompt.substr(from, 48).c_str());
    }

    // 3. Multimodal detection: a prompt containing images cannot fully describe image embeddings with text token IDs,
    //    so always recompute in full and collect all images in history order.
    const std::string marker = mtmd_default_marker();
    auto countMarkers = [&marker](const std::string & text) {
        size_t count = 0;
        for (size_t p = 0; (p = text.find(marker, p)) != std::string::npos; p += marker.size()) {
            count++;
        }
        return count;
    };
    size_t nMarkers = countMarkers(suffix);
    const bool hasMedia = nMarkers > 0;
    if (hasMedia && !m_mtmd) {
        err = "对话包含图片，但当前模型未加载 mmproj（多模态投影），无法处理";
        return false;
    }
    // mtmd image embeddings cannot be equivalently represented by a text token sequence. To keep the KV prefix strictly consistent,
    // prompts containing images are always recomputed in full, and later messages containing historical images follow the same conservative strategy.
    if (hasMedia) {
        reuse = false;
        suffix = prompt;
        nMarkers = countMarkers(prompt);
    }
    std::vector<std::string> mediaPaths;
    if (hasMedia) {
        if (reuse) {
            mediaPaths = history.back().imagePaths;
        } else {
            for (const auto & m : effective) {
                mediaPaths.insert(mediaPaths.end(), m.imagePaths.begin(), m.imagePaths.end());
            }
        }
        if (mediaPaths.size() != nMarkers) {
            err = "图片数量与消息中的媒体标记数量不匹配";
            return false;
        }
    }
    (void) lastMsgHasImages;

    llama_batch batch = llama_batch_init(m_nBatch, 0, 1);
    int32_t nDecoded = 0; // Number of tokens actually newly decoded in this turn

    if (hasMedia) {
        // -- Multimodal path: mtmd_tokenize_from_parts tokenization + mtmd_helper_eval_chunks decoding --

        // Load image bitmaps (must stay alive during tokenize + encode)
        std::vector<mtmd_bitmap *> bitmaps;
        bitmaps.reserve(mediaPaths.size());
        for (const auto & path : mediaPaths) {
            const mtmd_helper_bitmap_wrapper wrapper =
                mtmd_helper_bitmap_init_from_file(m_mtmd.get(), path.c_str(), false, mtmd_helper_init_opt_default());
            if (!wrapper.bitmap) {
                for (auto * b : bitmaps) {
                    mtmd_bitmap_free(b);
                }
                llama_batch_free(batch);
                err = "图片加载失败：" + path;
                return false;
            }
            bitmaps.push_back(wrapper.bitmap);
        }

        // Split text into segments by marker and interleave them with bitmaps into parts
        std::vector<std::string> segments;
        segments.reserve(nMarkers + 1);
        {
            size_t start = 0;
            size_t pos = 0;
            while ((pos = suffix.find(marker, start)) != std::string::npos) {
                segments.push_back(suffix.substr(start, pos - start));
                start = pos + marker.size();
            }
            segments.push_back(suffix.substr(start));
        }

        std::vector<mtmd_input_text> texts(segments.size());
        std::vector<mtmd_input_part> parts;
        parts.reserve(segments.size() + bitmaps.size());
        for (size_t i = 0; i < segments.size(); i++) {
            texts[i] = {segments[i].data(), segments[i].size(), /* add_special */ false, /* parse_special */ true};
            parts.push_back({&texts[i], nullptr});
            if (i < bitmaps.size()) {
                parts.push_back({nullptr, bitmaps[i]});
            }
        }
        std::vector<const mtmd_input_part *> partsPtr;
        partsPtr.reserve(parts.size());
        for (const auto & p : parts) {
            partsPtr.push_back(&p);
        }

        mtmd_input_chunks * chunks = mtmd_input_chunks_init();
        // Same as the text-only path: prepend BOS when the KV is empty (full recompute)
        const int32_t resTok = mtmd_tokenize_from_parts(m_mtmd.get(), chunks,
                                                        partsPtr.data(), partsPtr.size(), !reuse);
        if (resTok != 0) {
            mtmd_input_chunks_free(chunks);
            for (auto * b : bitmaps) {
                mtmd_bitmap_free(b);
            }
            llama_batch_free(batch);
            err = "多模态分词失败（错误码 " + std::to_string(resTok) + "）";
            return false;
        }

        if (!reuse) {
            llama_memory_clear(llama_get_memory(m_ctx), true);
            m_kvSize = 0;
            m_kvHasMedia = false;
            m_decodedText.clear();
            m_decodedTokens.clear();
        }

        // Decode all chunks (text decoding + image encoding/embedding in one step)
        llama_pos newPos = (llama_pos) m_kvSize;
        const int32_t resEval = mtmd_helper_eval_chunks(m_mtmd.get(), m_ctx, chunks,
                                                        newPos, 0, (int32_t) m_nBatch,
                                                        /* logits_last */ true, &newPos);
        if (resEval != 0) {
            mtmd_input_chunks_free(chunks);
            for (auto * b : bitmaps) {
                mtmd_bitmap_free(b);
            }
            llama_batch_free(batch);
            m_kvSize = 0;
            m_kvHasMedia = false;
            m_decodedText.clear();
            m_decodedTokens.clear();
            llama_memory_clear(llama_get_memory(m_ctx), true); // KV state is unreliable after a failure; reset it
            err = "多模态解码失败（错误码 " + std::to_string(resEval) + "）";
            return false;
        }
        nDecoded = (int32_t) ((llama_pos) newPos - (llama_pos) m_kvSize);
        m_kvSize = (size_t) newPos;
        m_kvHasMedia = true; // The multimodal path always contains image embeddings
        m_decodedText = prompt;
        m_decodedTokens.clear();

        mtmd_input_chunks_free(chunks);
        for (auto * b : bitmaps) {
            mtmd_bitmap_free(b);
        }
    } else {
        // -- Text-only path --
        // 3. Tokenize (parse_special=true: special tokens such as <|im_start|> in the template must be parsed)
        std::vector<llama_token> promptTokens(prompt.size() + 16);
        int32_t nTok = llama_tokenize(vocab, prompt.c_str(), (int32_t) prompt.size(),
                                      promptTokens.data(), (int32_t) promptTokens.size(), false, true);
        if (nTok < 0) {
            promptTokens.resize((size_t) -nTok);
            nTok = llama_tokenize(vocab, prompt.c_str(), (int32_t) prompt.size(),
                                  promptTokens.data(), (int32_t) promptTokens.size(), false, true);
        }
        if (nTok <= 0) {
            llama_batch_free(batch);
            err = "提示词分词结果为空";
            return false;
        }
        promptTokens.resize((size_t) nTok);

        if (llama_vocab_get_add_bos(vocab)) {
            const llama_token tokBos = llama_vocab_bos(vocab);
            if (promptTokens.empty() || promptTokens.front() != tokBos) {
                promptTokens.insert(promptTokens.begin(), tokBos);
            }
        }

        size_t commonTokens = 0;
        if (reuse) {
            const size_t decodedBefore = m_decodedTokens.size();
            const size_t limit = std::min(m_decodedTokens.size(), promptTokens.size());
            while (commonTokens < limit
                   && m_decodedTokens[commonTokens] == promptTokens[commonTokens]) {
                commonTokens++;
            }
            if (commonTokens < m_decodedTokens.size()) {
                const bool trimmed = commonTokens > 0
                    && commonTokens <= m_kvSize
                    && llama_memory_seq_rm(llama_get_memory(m_ctx), 0,
                                          (llama_pos) commonTokens, -1);
                if (trimmed) {
                    m_kvSize = commonTokens;
                    m_decodedTokens.resize(commonTokens);
                } else {
                    commonTokens = 0;
                }
            }
            if (getenv("QLLAMA_DEBUG_PROMPT") && commonTokens < decodedBefore) {
                fprintf(stderr, "[KV partial reuse] kept %zu tokens, truncated KV after the divergence\n", commonTokens);
            }
        }
        if (commonTokens == 0) {
            reuse = false;
        }

        std::vector<llama_token> tokens(promptTokens.begin() + (long) commonTokens,
                                        promptTokens.end());

        if (tokens.empty()) {
            llama_batch_free(batch);
            err = "本轮新增提示词 token 为空";
            return false;
        }

        // 4. Decode the prompt: when reusing, continue decoding from the end of the KV; otherwise clear the KV and decode from scratch
        if (!reuse) {
            llama_memory_clear(llama_get_memory(m_ctx), true);
            m_kvSize = 0;
            m_kvHasMedia = false;
            m_decodedText.clear();
            m_decodedTokens.clear();
        }
        // The start position must be read after clearing the KV (trimming/clearing the conversation triggers a full recompute)
        const int32_t startPos = (int32_t) m_kvSize;

        const int32_t nPrompt = (int32_t) tokens.size();
        for (int32_t pos = 0; pos < nPrompt; pos += (int32_t) m_nBatch) {
            const int32_t chunk = std::min<int32_t>((int32_t) m_nBatch, nPrompt - pos);
            batch.n_tokens = chunk;
            for (int32_t i = 0; i < chunk; i++) {
                batch.token   [i]    = tokens[pos + i];
                batch.pos     [i]    = startPos + pos + i;
                batch.n_seq_id[i]    = 1;
                batch.seq_id  [i][0] = 0;
                batch.logits  [i]    = false;
            }
            batch.logits[chunk - 1] = true; // Only the logits of the last prompt token are needed for sampling
            const int32_t code = llama_decode(m_ctx, batch);
            if (code != 0) {
                llama_batch_free(batch);
                m_kvSize = 0;
                m_kvHasMedia = false;
                m_decodedText.clear();
                m_decodedTokens.clear();
                llama_memory_clear(llama_get_memory(m_ctx), true); // KV state is unreliable after a failure; reset it
                err = decodeError(code);
                return false;
            }
            m_kvSize += (size_t) chunk;
        }
        m_decodedText = prompt;
        m_decodedTokens.insert(m_decodedTokens.end(), tokens.begin(), tokens.end());
        nDecoded = nPrompt;
    }

    result.prompt_tokens = nDecoded;
    if (onContext) {
        onContext(m_kvSize, m_nCtx); // Context usage after prompt decoding completes
    }

    // Sampler chain: top-k → top-p → min-p → temperature → distribution sampling
    llama_sampler * smpl = llama_sampler_chain_init(llama_sampler_chain_default_params());
    llama_sampler_chain_add(smpl, llama_sampler_init_top_k(opts.top_k));
    llama_sampler_chain_add(smpl, llama_sampler_init_top_p(opts.top_p, 1));
    llama_sampler_chain_add(smpl, llama_sampler_init_min_p(opts.min_p, 1));
    llama_sampler_chain_add(smpl, llama_sampler_init_temp(opts.temperature));
    llama_sampler_chain_add(smpl, llama_sampler_init_dist(opts.seed));

    // Token-by-token generation
    char pieceBuf[512];

    const auto t0 = std::chrono::steady_clock::now();
    int32_t nGen = 0;
    std::string replyRaw;
    bool limitReached = false;
    while (nGen < opts.n_predict) {
        if (stopFlag.load(std::memory_order_relaxed)) {
            result.stopped = true; // Partial text is valid, but the caller needs to know the result was stopped
            break;
        }
        if (m_nCtx > 0 && m_kvSize + 1 >= m_nCtx) {
            limitReached = true; // Context is full; stop generating (to avoid a llama_decode error)
            break;
        }

        const llama_token tok = llama_sampler_sample(smpl, m_ctx, -1);
        llama_sampler_accept(smpl, tok);
        const bool isEog = llama_vocab_is_eog(vocab, tok);

        // Special tokens (e.g., <think>) render as empty; EOG does not enter user-visible text either
        if (!isEog) {
            const int32_t pieceLen = llama_token_to_piece(vocab, tok, pieceBuf, sizeof(pieceBuf) - 1, 0, false);
            if (pieceLen > 0) {
                pieceBuf[pieceLen] = '\0';
                replyRaw.append(pieceBuf, (size_t) pieceLen);
                if (onPiece) {
                    onPiece(std::string(pieceBuf, (size_t) pieceLen));
                }
            }
        }

        // Decode the sampled token (including EOG). The end marker must enter the KV:
        // the m_decodedText rebuilt at the end includes the end marker that the template appends for the assistant,
        // and text-prefix reuse in the next turn requires the corresponding token to actually exist in the KV; otherwise the context is one position short and lacks the boundary marker.
        batch.n_tokens = 1;
        batch.token   [0]    = tok;
        batch.pos     [0]    = (int32_t) m_kvSize; // KV position follows the already decoded content
        batch.n_seq_id[0]    = 1;
        batch.seq_id  [0][0] = 0;
        batch.logits  [0]    = !isEog; // No sampling after the end marker, so no logits needed
        const int32_t code = llama_decode(m_ctx, batch);
        if (code != 0) {
            if (isEog) {
                // Reply is complete; if decoding the end marker fails, reset the KV so the next turn recomputes in full automatically
                m_kvSize = 0;
                m_kvHasMedia = false;
                m_decodedText.clear();
                m_decodedTokens.clear();
                llama_memory_clear(llama_get_memory(m_ctx), true);
                break;
            }
            llama_batch_free(batch);
            llama_sampler_free(smpl);
            m_kvSize = 0;
            m_kvHasMedia = false;
            m_decodedText.clear();
            m_decodedTokens.clear();
            llama_memory_clear(llama_get_memory(m_ctx), true);
            err = decodeError(code);
            return false;
        }
        m_kvSize++;
        m_decodedTokens.push_back(tok);
        if (isEog) {
            break; // The model is done (EOS / EOT or another end marker)
        }
        nGen++;
        if (onContext && (nGen % 8 == 0)) {
            onContext(m_kvSize, m_nCtx); // Updated every 8 tokens during generation
        }
    }

    llama_sampler_free(smpl);
    llama_batch_free(batch);

    // Render alignment (ensures the next turn's rendered text shares a prefix with the decoded text):
    // rebuild the state text with the renderer itself -- append an empty user placeholder to the end of the full history (including this turn's reply),
    // so the last assistant message renders as a "history message" (without a thinking block or generation prompt),
    // then subtract the empty user placeholder part. The next turn's full rendering necessarily has this text as its prefix.
    // token-level comparison truncates the KV at tokenization divergence; when text alignment fails, the next turn recomputes in full automatically.
    std::string stateRender;
    std::string tmpErr;
    {
        std::vector<ChatMessage> stateHistory = effective;
        stateHistory.push_back(ChatMessage{"assistant", replyRaw});
        stateHistory.push_back(ChatMessage{"user", ""}); // Empty user placeholder
        if (renderPrompt(stateHistory, opts, stateRender, tmpErr, /* skipEmpty */ false, /* withGenPrompt */ false)) {
            // Empty user placeholder part: obtained by rendering a single empty user message separately
            std::string emptyUserPart;
            if (renderPrompt({{"user", ""}}, opts, emptyUserPart, tmpErr, /* skipEmpty */ false, /* withGenPrompt */ false)
                && stateRender.size() >= emptyUserPart.size()
                && stateRender.compare(stateRender.size() - emptyUserPart.size(),
                                       emptyUserPart.size(), emptyUserPart) == 0) {
                m_decodedText = stateRender.substr(0, stateRender.size() - emptyUserPart.size());
            } else {
                m_decodedText = stateRender; // Fallback: use the whole result as state text if placeholder detection fails
            }
        } else {
            m_decodedText = prompt; // Fallback: revert to the old alignment method if rendering fails
        }
    }

    const double secs = std::chrono::duration<double>(std::chrono::steady_clock::now() - t0).count();
    result.generated_tokens = nGen;
    result.tokens_per_sec   = secs > 0.0 ? (double) nGen / secs : 0.0;
    result.context_tokens   = (int32_t) m_kvSize;
    result.context_capacity = (int32_t) m_nCtx;
    result.context_limit_reached = limitReached;
    if (onContext) {
        onContext(m_kvSize, m_nCtx);
    }
    return true;
}
