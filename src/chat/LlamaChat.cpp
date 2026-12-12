#include "chat/LlamaChat.h"

#include <climits>

#include <algorithm>
#include <cctype>
#include <chrono>
#include <cstdio>
#include <cstdlib>
#include <cstring>
#include <fstream>
#include <memory>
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

size_t countOccurrences(const std::string & text, const std::string & needle) {
    size_t count = 0;
    for (size_t pos = 0; (pos = text.find(needle, pos)) != std::string::npos; pos += needle.size()) {
        count++;
    }
    return count;
}

} // namespace

LlamaChat::~LlamaChat() {
    unload();
}

// Loads a GGUF model and optional mmproj projector, creates the llama context, and reads the
// chat template. When stopFlag is set, the progress callback aborts a long model load early.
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
        if (opts.image_max_tokens > 0) {
            // Dynamic-resolution projectors (Qwen-VL etc.) resize the image to fit this token cap;
            // fixed-resolution projectors ignore it.
            mtmdParams.image_max_tokens = opts.image_max_tokens;
            if (mtmdParams.image_min_tokens > opts.image_max_tokens) {
                mtmdParams.image_min_tokens = opts.image_max_tokens;
            }
        }
        // Vision models with non-causal attention require the whole image to be decoded in a single ubatch
        const mtmd_memory_usage mem = mtmd_get_memory_usage(opts.mmprojPath.c_str(), mtmdParams);
        const int n_ubatch = (int) llama_n_ubatch(m_ctx);
        if (mem.use_non_causal && mem.image_max_tokens > n_ubatch) {
            mtmdParams.image_max_tokens = n_ubatch;
            mtmdParams.image_min_tokens = std::min(mtmdParams.image_min_tokens, n_ubatch);
        }
        m_imageTokenReserve = mtmdParams.image_max_tokens > 0 ? mtmdParams.image_max_tokens : 1280;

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

// Releases the multimodal projector, chat templates, context, and model. Safe to call repeatedly.
void LlamaChat::unload() {
    m_mtmd.reset();
    m_tmpls.reset();
    m_kvSize = 0;
    m_nCtx = 0;
    m_kvHasMedia = false;
    m_imageTokenReserve = 1280;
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

// Returns llama.cpp's human-readable model description, or an empty string when no model is loaded.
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

// Applies the model's chat template to `history`. `skipEmpty` controls whether empty messages are
// rendered, and `withGenPrompt` controls whether the trailing assistant generation prompt is added.
bool LlamaChat::renderPrompt(const std::vector<ChatMessage> & history,
                             const ChatOptions & opts,
                             std::string & promptOut,
                             std::string & err,
                             bool skipEmpty,
                             bool withGenPrompt) const {
    const bool debugPrompt = getenv("QLLAMA_DEBUG_PROMPT") != nullptr;
    if (debugPrompt) {
        fprintf(stderr, "\n===== renderPrompt input =====\n");
        fprintf(stderr, "skipEmpty=%d withGenPrompt=%d messages=%zu\n",
                skipEmpty ? 1 : 0, withGenPrompt ? 1 : 0, history.size());
        for (size_t i = 0; i < history.size(); i++) {
            const ChatMessage & m = history[i];
            fprintf(stderr, "[%zu] role=%s images=%zu\n%s\n---\n",
                    i, m.role.c_str(), m.imagePaths.size(), m.content.c_str());
        }
    }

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

    // Debug: with QLLAMA_DEBUG_PROMPT=1, print the rendered prompt and the alternative template result
    if (debugPrompt) {
        fprintf(stderr, "\n===== renderPrompt output =====\n%s\n===== End =====\n", promptOut.c_str());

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

// Runs one blocking generation turn: prepares and trims the history, decodes the prompt with KV
// reuse, streams sampled tokens through onPiece, and updates the KV/state for the next turn.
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

    // 1. Validate images and render the prompt; when the context is exceeded, trim the oldest
    //    messages by turn (automatic sliding window). Always keep the system prompt and the last
    //    message. Trimming shortens the rendered prompt, but the token-level prefix check in
    //    decodeTextPrompt() still reuses the shared KV prefix (usually the system prompt) and only
    //    re-decodes the tokens after the first divergence.
    std::vector<ChatMessage> effective;
    if (!prepareHistory(history, effective, result, err)) {
        return false;
    }

    std::string prompt;
    int32_t omitted = 0;
    if (!renderWithContextBudget(effective, opts, prompt, omitted, err)) {
        return false;
    }
    result.omitted_messages = omitted;
    if (omitted > 0) {
        fprintf(stderr, "[context trim] omitted %d older messages to fit the context\n", omitted);
    }

    // 2. Decide whether the KV prefix can be reused and collect images in history order
    PromptPlan plan;
    if (!planPrompt(effective, prompt, plan, err)) {
        return false;
    }

    // 3. Decode the prompt: multimodal (text + image embeddings) or text-only
    llama_batch batch = llama_batch_init(m_nBatch, 0, 1);
    int32_t nDecoded = 0;
    const bool decoded = plan.mediaCount > 0
        ? decodeMultimodalPrompt(plan, nDecoded, err)
        : decodeTextPrompt(plan, batch, nDecoded, err);
    if (!decoded) {
        llama_batch_free(batch);
        return false;
    }

    result.prompt_tokens = nDecoded;
    if (onContext) {
        onContext(m_kvSize, m_nCtx); // Context usage after prompt decoding completes
    }

    // 4. Sample and decode the reply token by token
    const auto t0 = std::chrono::steady_clock::now();
    int32_t nGen = 0;
    std::string replyRaw;
    bool limitReached = false;
    const bool generated = generateReply(opts, onPiece, stopFlag, onContext, batch,
                                         result, replyRaw, nGen, limitReached, err);
    llama_batch_free(batch);
    if (!generated) {
        return false;
    }

    // 5. Align the cached text with the next turn's full rendering, then fill in the statistics
    alignStateText(effective, opts, prompt, replyRaw);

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

// Copies the conversation into `effective`, validates image paths, and drops images that no
// longer exist from historical messages. A missing image in the current (last) message still
// fails the turn; for older messages, its path and corresponding <__media__> marker are removed
// and result.missing_images is incremented. Returns false only when the current message cannot
// be used because one of its images is unreadable.
bool LlamaChat::prepareHistory(const std::vector<ChatMessage> & history,
                               std::vector<ChatMessage> & effective,
                               ChatResult & result,
                               std::string & err) const {
    effective = history;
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
            // The UI prepends all media markers to the start of the content,
            // so deleting the first remaining marker is equivalent here.
            m.content.erase(pos, mediaMarker.size());
        }
        m.imagePaths = std::move(kept);
    }
    return true;
}

// Estimates the prompt size in tokens, including BOS and a conservative reserve for each image.
int32_t LlamaChat::estimatePromptTokens(const std::string & text) const {
    const llama_vocab * vocab = llama_model_get_vocab(m_model);
    std::vector<llama_token> tokens(text.size() + 16);
    int32_t n = llama_tokenize(vocab, text.c_str(), (int32_t) text.size(), tokens.data(),
                               (int32_t) tokens.size(), false, true);
    if (n < 0) {
        tokens.resize((size_t) -n);
        n = llama_tokenize(vocab, text.c_str(), (int32_t) text.size(), tokens.data(),
                           (int32_t) tokens.size(), false, true);
    }
    if (n < 0) {
        return INT32_MAX / 2;
    }
    int32_t total = n + (llama_vocab_get_add_bos(vocab) ? 1 : 0);
    // The image token count depends on the projection model; reserve the effective per-image cap to avoid
    // decode failure from underestimation (1280 when no explicit cap is configured).
    total += (int32_t) countOccurrences(text, mtmd_default_marker()) * m_imageTokenReserve;
    return total;
}

// Renders the prompt and, when auto_trim is enabled, removes the oldest complete turns until the
// prompt fits the context budget. Returns the number of omitted messages via omittedMessages.
bool LlamaChat::renderWithContextBudget(std::vector<ChatMessage> & effective,
                                        const ChatOptions & opts,
                                        std::string & prompt,
                                        int32_t & omittedMessages,
                                        std::string & err) const {
    omittedMessages = 0;
    if (!renderPrompt(effective, opts, prompt, err)) {
        return false;
    }
    if (m_nCtx == 0) {
        return true;
    }

    const int32_t cap = (int32_t) m_nCtx;
    const int32_t reserve = std::min<int32_t>(
        opts.n_predict > 0 ? opts.n_predict : 512,
        std::max<int32_t>(512, cap / 8));
    const int32_t budget = cap - reserve;
    int32_t estimate = estimatePromptTokens(prompt);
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
            omittedMessages += (int32_t) removeCount;
            if (!renderPrompt(effective, opts, prompt, err)) {
                return false;
            }
            estimate = estimatePromptTokens(prompt);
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
    return true;
}

// Builds the decoding plan: detects whether the rendered prompt extends the cached KV prefix,
// rejects prompts with images when mmproj is missing, and collects image paths in history order.
bool LlamaChat::planPrompt(const std::vector<ChatMessage> & effective,
                           const std::string & prompt,
                           PromptPlan & plan,
                           std::string & err) const {
    plan.prompt = prompt;
    const bool debugPlan = getenv("QLLAMA_DEBUG_PROMPT") != nullptr;

    // Incremental reuse for long conversations and message-level branching:
    // The text prefix is only used to locate the likely divergence point and to isolate newly added
    // media markers; decodeTextPrompt() performs the authoritative comparison on actual token IDs.
    // Reuse is attempted whenever the KV holds text tokens, even when the new prompt is shorter or
    // diverges in the middle. This covers "regenerate" (the new prompt is a prefix of the cached
    // text) and "edit an earlier message" (the shared prefix ends inside the edited turn), both of
    // which reuse the common KV prefix instead of recomputing the whole conversation.
    size_t commonText = 0;
    if (!m_kvHasMedia && !m_decodedText.empty()) {
        const size_t limit = std::min(prompt.size(), m_decodedText.size());
        while (commonText < limit && prompt[commonText] == m_decodedText[commonText]) {
            commonText++;
        }
    }
    // The KV length and the recorded token IDs must agree before a prefix can be trusted. A
    // mismatch (for example after an interrupted decode) disables reuse so the next turn clears
    // the cache and recomputes in full instead of resuming at the wrong position.
    plan.reuse = !m_kvHasMedia && m_kvSize > 0
                 && m_decodedTokens.size() == m_kvSize
                 && commonText > 0;

    // Logged once at the final decision point, after media handling may have overridden reuse.
    auto logPlan = [&](const char * reason) {
        if (debugPlan) {
            fprintf(stderr, "[KV plan] reuse=%d commonText=%zu prompt=%zu cached=%zu media=%zu%s\n",
                    plan.reuse ? 1 : 0, commonText, prompt.size(), m_decodedText.size(),
                    plan.mediaCount, reason);
        }
    };

    // The suffix is only meaningful for counting media markers; the text-only path re-tokenizes the
    // full prompt and computes the exact token prefix itself.
    plan.suffix = plan.reuse ? prompt.substr(commonText) : prompt;

    // Multimodal detection: a prompt containing images cannot fully describe image embeddings with text token IDs,
    // so always recompute in full and collect all images in history order.
    const std::string marker = mtmd_default_marker();
    plan.mediaCount = countOccurrences(plan.suffix, marker);
    if (plan.mediaCount == 0) {
        logPlan(m_kvHasMedia ? " (media in KV: full recompute)" : "");
        return true;
    }
    if (!m_mtmd) {
        err = "对话包含图片，但当前模型未加载 mmproj（多模态投影），无法处理";
        return false;
    }

    // mtmd image embeddings cannot be equivalently represented by a text token sequence. To keep the KV prefix strictly consistent,
    // prompts containing images are always recomputed in full, and later messages containing historical images follow the same conservative strategy.
    plan.reuse = false;
    plan.suffix = prompt;
    plan.mediaCount = countOccurrences(prompt, marker);
    for (const auto & m : effective) {
        plan.mediaPaths.insert(plan.mediaPaths.end(), m.imagePaths.begin(), m.imagePaths.end());
    }
    if (plan.mediaPaths.size() != plan.mediaCount) {
        err = "图片数量与消息中的媒体标记数量不匹配";
        return false;
    }
    logPlan(" (media in prompt: full recompute)");
    return true;
}

// Tokenizes text and image placeholders together, then decodes all chunks through mtmd. Prompts
// containing images always clear the KV and recompute from scratch.
bool LlamaChat::decodeMultimodalPrompt(const PromptPlan & plan,
                                       int32_t & decodedTokens,
                                       std::string & err) {
    const std::string marker = mtmd_default_marker();

    // Load image bitmaps (must stay alive during tokenize + encode)
    std::vector<mtmd::bitmap_ptr> bitmaps;
    bitmaps.reserve(plan.mediaPaths.size());
    for (const auto & path : plan.mediaPaths) {
        const mtmd_helper_bitmap_wrapper wrapper =
            mtmd_helper_bitmap_init_from_file(m_mtmd.get(), path.c_str(), false, mtmd_helper_init_opt_default());
        if (!wrapper.bitmap) {
            err = "图片加载失败：" + path;
            return false;
        }
        bitmaps.emplace_back(wrapper.bitmap);
    }

    // Split text into segments by marker and interleave them with bitmaps into parts
    std::vector<std::string> segments;
    segments.reserve(plan.mediaCount + 1);
    {
        size_t start = 0;
        size_t pos = 0;
        while ((pos = plan.suffix.find(marker, start)) != std::string::npos) {
            segments.push_back(plan.suffix.substr(start, pos - start));
            start = pos + marker.size();
        }
        segments.push_back(plan.suffix.substr(start));
    }

    std::vector<mtmd_input_text> texts(segments.size());
    std::vector<mtmd_input_part> parts;
    parts.reserve(segments.size() + bitmaps.size());
    for (size_t i = 0; i < segments.size(); i++) {
        texts[i] = {segments[i].data(), segments[i].size(), /* add_special */ false, /* parse_special */ true};
        parts.push_back({&texts[i], nullptr});
        if (i < bitmaps.size()) {
            parts.push_back({nullptr, bitmaps[i].get()});
        }
    }
    std::vector<const mtmd_input_part *> partsPtr;
    partsPtr.reserve(parts.size());
    for (const auto & p : parts) {
        partsPtr.push_back(&p);
    }

    mtmd::input_chunks_ptr chunks(mtmd_input_chunks_init());
    if (!chunks) {
        err = "多模态分词初始化失败";
        return false;
    }
    // Same as the text-only path: prepend BOS when the KV is empty (full recompute)
    const int32_t resTok = mtmd_tokenize_from_parts(m_mtmd.get(), chunks.get(),
                                                    partsPtr.data(), partsPtr.size(), !plan.reuse);
    if (resTok != 0) {
        err = "多模态分词失败（错误码 " + std::to_string(resTok) + "）";
        return false;
    }

    if (!plan.reuse) {
        resetKv();
    }

    // Decode all chunks (text decoding + image encoding/embedding in one step)
    llama_pos newPos = (llama_pos) m_kvSize;
    const int32_t resEval = mtmd_helper_eval_chunks(m_mtmd.get(), m_ctx, chunks.get(),
                                                    newPos, 0, (int32_t) m_nBatch,
                                                    /* logits_last */ true, &newPos);
    if (resEval != 0) {
        resetKv(); // KV state is unreliable after a failure; reset it
        err = "多模态解码失败（错误码 " + std::to_string(resEval) + "）";
        return false;
    }
    decodedTokens = (int32_t) (newPos - (llama_pos) m_kvSize);
    m_kvSize = (size_t) newPos;
    m_kvHasMedia = true; // The multimodal path always contains image embeddings
    m_decodedText = plan.prompt;
    m_decodedTokens.clear();
    return true;
}

// Tokenizes the prompt, reuses the longest common token prefix when possible, and decodes only
// the remaining tokens in n_batch-sized chunks.
bool LlamaChat::decodeTextPrompt(const PromptPlan & plan,
                                 llama_batch & batch,
                                 int32_t & decodedTokens,
                                 std::string & err) {
    const llama_vocab * vocab = llama_model_get_vocab(m_model);

    // Tokenize (parse_special=true: special tokens such as <|im_start|> in the template must be parsed)
    std::vector<llama_token> promptTokens(plan.prompt.size() + 16);
    int32_t nTok = llama_tokenize(vocab, plan.prompt.c_str(), (int32_t) plan.prompt.size(),
                                  promptTokens.data(), (int32_t) promptTokens.size(), false, true);
    if (nTok < 0) {
        promptTokens.resize((size_t) -nTok);
        nTok = llama_tokenize(vocab, plan.prompt.c_str(), (int32_t) plan.prompt.size(),
                              promptTokens.data(), (int32_t) promptTokens.size(), false, true);
    }
    if (nTok <= 0) {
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

    bool reuse = plan.reuse;
    size_t commonTokens = 0;
    if (reuse) {
        const size_t decodedBefore = m_decodedTokens.size();
        const size_t limit = std::min(m_decodedTokens.size(), promptTokens.size());
        while (commonTokens < limit
               && m_decodedTokens[commonTokens] == promptTokens[commonTokens]) {
            commonTokens++;
        }

        // The new prompt may be a prefix of the cached sequence: regenerating a reply or editing
        // the tail of the conversation produces exactly this shape. All prompt tokens would then
        // already be in the KV, but the logits buffer belongs to the last generated token, not to
        // the prompt. Keep the final prompt token out of the KV and decode it again so sampling
        // starts from fresh logits.
        if (commonTokens == promptTokens.size() && commonTokens > 0) {
            commonTokens--;
        }

        if (commonTokens < m_decodedTokens.size()) {
            const bool trimmed = commonTokens > 0
                && commonTokens <= m_kvSize
                && llama_memory_seq_rm(llama_get_memory(m_ctx), 0,(llama_pos) commonTokens, -1);
            if (trimmed) {
                m_kvSize = commonTokens;
                m_decodedTokens.resize(commonTokens);
            } else {
                commonTokens = 0;
            }
        }
        if (getenv("QLLAMA_DEBUG_PROMPT")) {
            fprintf(stderr, "[KV decode] commonTokens=%zu promptTokens=%zu cachedTokens=%zu reuse=%d\n",
                    commonTokens, promptTokens.size(), decodedBefore, commonTokens > 0 ? 1 : 0);
        }
    }
    if (commonTokens == 0) {
        reuse = false;
    }

    std::vector<llama_token> tokens(promptTokens.begin() + (long) commonTokens,
                                    promptTokens.end());
    if (tokens.empty()) {
        err = "本轮新增提示词 token 为空";
        return false;
    }

    // Decode the prompt: when reusing, continue decoding from the end of the KV; otherwise clear the KV and decode from scratch
    if (!reuse) {
        resetKv();
    }
    // Read the start position after any trim or clear: rejected reuse resets the KV to zero here.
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
        // Record the token IDs before decoding and advance the KV length only after a successful
        // decode. If the insertion throws, neither the KV nor the bookkeeping has changed; if the
        // decode fails, resetKv() clears both. This keeps m_decodedTokens and m_kvSize in step.
        m_decodedTokens.insert(m_decodedTokens.end(),
                               tokens.begin() + pos, tokens.begin() + pos + chunk);
        const int32_t code = llama_decode(m_ctx, batch);
        if (code != 0) {
            resetKv(); // KV state is unreliable after a failure; reset it
            err = decodeError(code);
            return false;
        }
        m_kvSize += (size_t) chunk;
    }
    m_decodedText = plan.prompt;
    decodedTokens = nPrompt;
    return true;
}

// Samples and decodes reply tokens until EOG, n_predict, the context limit, or a user stop.
// Non-EOG tokens are streamed through onPiece and progress is reported through onContext.
bool LlamaChat::generateReply(const ChatOptions & opts,
                              const std::function<void(const std::string &)> & onPiece,
                              const std::atomic_bool & stopFlag,
                              const std::function<void(size_t, size_t)> & onContext,
                              llama_batch & batch,
                              ChatResult & result,
                              std::string & replyRaw,
                              int32_t & generatedTokens,
                              bool & limitReached,
                              std::string & err) {
    const llama_vocab * vocab = llama_model_get_vocab(m_model);

    // Sampler chain: top-k → top-p → min-p → temperature → distribution sampling
    std::unique_ptr<llama_sampler, decltype(&llama_sampler_free)> smpl(
        llama_sampler_chain_init(llama_sampler_chain_default_params()), llama_sampler_free);
    llama_sampler_chain_add(smpl.get(), llama_sampler_init_top_k(opts.top_k));
    llama_sampler_chain_add(smpl.get(), llama_sampler_init_top_p(opts.top_p, 1));
    llama_sampler_chain_add(smpl.get(), llama_sampler_init_min_p(opts.min_p, 1));
    llama_sampler_chain_add(smpl.get(), llama_sampler_init_temp(opts.temperature));
    llama_sampler_chain_add(smpl.get(), llama_sampler_init_dist(opts.seed));

    // Token-by-token generation
    char pieceBuf[512];
    generatedTokens = 0;
    replyRaw.clear();
    limitReached = false;
    while (generatedTokens < opts.n_predict) {
        if (stopFlag.load(std::memory_order_relaxed)) {
            result.stopped = true; // Partial text is valid, but the caller needs to know the result was stopped
            break;
        }
        if (m_nCtx > 0 && m_kvSize + 1 >= m_nCtx) {
            limitReached = true; // Context is full; stop generating (to avoid a llama_decode error)
            break;
        }

        const llama_token tok = llama_sampler_sample(smpl.get(), m_ctx, -1);
        llama_sampler_accept(smpl.get(), tok);
        const bool isEog = llama_vocab_is_eog(vocab, tok);

        // Special tokens (e.g.,  thinking) render as empty; EOG does not enter user-visible text either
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
                resetKv();
                break;
            }
            resetKv();
            err = decodeError(code);
            return false;
        }
        // m_kvSize tracks the token that llama_decode() has just committed. m_decodedTokens is
        // appended after it; if the allocation fails, the two values diverge and the reuse check
        // in planPrompt() forces a full recompute instead of resuming from the wrong position.
        m_kvSize++;
        m_decodedTokens.push_back(tok);
        if (isEog) {
            break; // The model is done (EOS / EOT or another end marker)
        }
        generatedTokens++;
        if (onContext && (generatedTokens % 8 == 0)) {
            onContext(m_kvSize, m_nCtx); // Updated every 8 tokens during generation
        }
    }
    return true;
}

// Rebuilds m_decodedText so it matches the next turn's full rendering, allowing the text-prefix
// KV reuse check to succeed without re-decoding the assistant reply.
void LlamaChat::alignStateText(const std::vector<ChatMessage> & effective,
                               const ChatOptions & opts,
                               const std::string & prompt,
                               const std::string & replyRaw) {
    // Render alignment (ensures the next turn's rendered text shares a prefix with the decoded text):
    // rebuild the state text with the renderer itself -- append an empty user placeholder to the end of the full history (including this turn's reply),
    // so the last assistant message renders as a "history message" (without a thinking block or generation prompt),
    // then subtract the empty user placeholder part. The next turn's full rendering necessarily has this text as its prefix.
    // token-level comparison truncates the KV at tokenization divergence; when text alignment fails,
    // the next turn falls back to that token check and only keeps the prefix that really matches.
    std::string stateRender;
    std::string tmpErr;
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

// Clears the KV cache and all bookkeeping that tracks the decoded prefix.
void LlamaChat::resetKv() {
    m_kvSize = 0;
    m_kvHasMedia = false;
    m_decodedText.clear();
    m_decodedTokens.clear();
    llama_memory_clear(llama_get_memory(m_ctx), true);
}
