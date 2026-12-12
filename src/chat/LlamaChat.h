#pragma once

// llama.cpp 0.9.0: C API + common chat template API + mtmd multimodal API
#include "llama.h"
#include "chat.h"
#include "mtmd.h"
#include "mtmd-helper.h"

#include <atomic>
#include <cstdint>
#include <functional>
#include <string>
#include <vector>

// A chat message (role: system / user / assistant)
// imagePaths is only valid for user messages: images correspond in order to the <__media__> markers in content
// timestampMs: message time (Unix milliseconds); 0 means unknown (legacy session or system message);
// after persistence, used when rebuilding the chat history to show the original time instead of the rebuild time.
struct ChatMessage {
    std::string role;
    std::string content;
    std::vector<std::string> imagePaths;
    int64_t timestampMs = 0;
};

// Generation parameters
struct ChatOptions {
    // -- Applied when loading the model --
    uint32_t n_ctx        = 16384;             // Context length (KV cache size)
    uint32_t n_batch      = 512;               // Batch size for a single llama_decode call
    int32_t  n_gpu_layers = -1;                // Layers offloaded to GPU: -1 = all, 0 = CPU only
    int32_t  n_threads    = 0;                 // CPU threads: 0 = automatic
    std::string mmprojPath;                    // Optional: multimodal projection model (GGUF containing "mmproj"); enables sending images
    int32_t  image_max_tokens = 768;           // Per-image visual token cap; 0 = model default (dynamic-resolution models only)
    // -- Applied during generation --
    int32_t  n_predict    = 2048;              // Maximum tokens per reply
    float    temperature  = 0.70f;
    int32_t  top_k        = 40;                // <= 0 disables it
    float    top_p        = 0.95f;
    float    min_p        = 0.05f;
    uint32_t seed         = LLAMA_DEFAULT_SEED; // LLAMA_DEFAULT_SEED = random seed
    bool     enable_thinking = false;          // Whether to allow the model's thinking mode (supported by Qwen3 and others)
    bool     auto_trim      = true;            // Automatically omit older messages when the context is full
    int32_t  history_image_turns = 1;          // Keep images only in the newest N user messages; older images become text
};

// Statistics for a single generation
struct ChatResult {
    int32_t prompt_tokens    = 0;
    int32_t generated_tokens = 0;
    double  tokens_per_sec   = 0.0;
    int32_t context_tokens   = 0; // KV length at the end of generation
    int32_t context_capacity = 0; // n_ctx capacity
    int32_t omitted_messages = 0; // Number of history messages omitted to fit the context
    int32_t missing_images = 0;   // Missing historical image files were skipped automatically and no longer fail the whole turn
    bool    context_limit_reached = false; // Reply was truncated by the context limit
    bool    stopped = false;      // Generation loop ended early due to user stop (partial text is valid)
};

// Thin wrapper around llama.cpp: model loading + chat template rendering + sampling generation + multimodal (images).
// All methods are blocking and should be called from a worker thread.
class LlamaChat {
public:
    ~LlamaChat();

    // When stopFlag is non-null, respond to cancellation via llama's progress callback (avoids long waits when closing the window)
    bool load(const std::string & modelPath, const ChatOptions & opts, std::string & err,
              const std::atomic_bool * stopFlag = nullptr);
    void unload();
    bool isLoaded() const { return m_ctx != nullptr; }

    // Whether mmproj (multimodal projection model) is loaded; determines whether images can be sent
    bool hasVision() const { return m_mtmd != nullptr; }

    // Model type description, e.g. "gemma3 4B Q4_K - Medium"
    std::string modelDesc() const;

    // Context usage (KV token count / n_ctx capacity)
    size_t contextTokens() const { return m_kvSize; }
    size_t contextCapacity() const { return m_nCtx; }

    // Generate a reply from the history; invoke on_piece once for each produced piece of text;
    // abort as soon as possible at the current token boundary when stopFlag is set.
    // The last message may carry images (imagePaths), which correspond in order to the <__media__> markers in content.
    // onContext(used, capacity) is called after prompt decoding, during generation (every 8 tokens), and at the end.
    // When false is returned, err holds the error description.
    bool chat(const std::vector<ChatMessage> & history,
              const ChatOptions & opts,
              const std::function<void(const std::string &)> & onPiece,
              const std::atomic_bool & stopFlag,
              ChatResult & result,
              std::string & err,
              const std::function<void(size_t, size_t)> & onContext = {});

private:
    // When skipEmpty=false, render empty messages (for aligned rendering of state text)
    // When withGenPrompt=false, do not append the trailing assistant generation prompt
    bool renderPrompt(const std::vector<ChatMessage> & history,
                      const ChatOptions & opts,
                      std::string & promptOut,
                      std::string & err,
                      bool skipEmpty = true,
                      bool withGenPrompt = true) const;

    // A rendered prompt plus the information needed to decode it incrementally
    struct PromptPlan {
        std::string prompt;                  // Full prompt rendered from the (possibly trimmed) history
        std::string suffix;                  // Prompt text after the common text prefix; used to count new media markers
        std::vector<std::string> mediaPaths; // Images in history order (multimodal prompts only)
        size_t mediaCount = 0;               // Number of <__media__> markers in the prompt
        bool reuse = false;                  // Whether the existing KV prefix can be reused
    };

    // Drop image markers of files that no longer exist from historical messages
    // (missing images in the newly sent message still fail the turn)
    bool prepareHistory(const std::vector<ChatMessage> & history,
                        std::vector<ChatMessage> & effective,
                        ChatResult & result,
                        std::string & err) const;

    // Rough prompt size including a conservative reserve for image embeddings
    int32_t estimatePromptTokens(const std::string & text) const;

    // Render the prompt and trim the oldest turns until it fits the context budget
    bool renderWithContextBudget(std::vector<ChatMessage> & effective,
                                 const ChatOptions & opts,
                                 std::string & prompt,
                                 int32_t & omittedMessages,
                                 std::string & err) const;

    // Choose the KV reuse strategy and collect images for multimodal prompts
    bool planPrompt(const std::vector<ChatMessage> & effective,
                    const std::string & prompt,
                    PromptPlan & plan,
                    std::string & err) const;

    // Decode the prompt through the multimodal path (text chunks + image embeddings)
    bool decodeMultimodalPrompt(const PromptPlan & plan,
                                int32_t & decodedTokens,
                                std::string & err);

    // Decode the prompt through the text-only path (tokenize + prefix reuse + batched decode)
    bool decodeTextPrompt(const PromptPlan & plan,
                          llama_batch & batch,
                          int32_t & decodedTokens,
                          std::string & err);

    // Sample and decode tokens until EOG, n_predict, the context limit, or a user stop
    bool generateReply(const ChatOptions & opts,
                       const std::function<void(const std::string &)> & onPiece,
                       const std::atomic_bool & stopFlag,
                       const std::function<void(size_t, size_t)> & onContext,
                       llama_batch & batch,
                       ChatResult & result,
                       std::string & replyRaw,
                       int32_t & generatedTokens,
                       bool & limitReached,
                       std::string & err);

    // Rebuild m_decodedText so the next turn's rendering shares its prefix
    void alignStateText(const std::vector<ChatMessage> & effective,
                        const ChatOptions & opts,
                        const std::string & prompt,
                        const std::string & replyRaw);

    // Clear the KV cache and all state tracking the decoded prefix
    void resetKv();

    llama_model *              m_model = nullptr;
    llama_context *            m_ctx   = nullptr;
    common_chat_templates_ptr  m_tmpls;
    mtmd::context_ptr          m_mtmd;
    uint32_t                   m_nBatch = 512; // Actual value of llama_n_batch()
    uint32_t                   m_nCtx   = 0;   // llama_n_ctx() (context capacity)

    // Incremental reuse for long conversations: state text = rendering of the full history (including the last reply,
    // with the assistant rendered as a history message) -- a normal follow-up has it as a text prefix, while branches
    // may diverge mid-text; decodeTextPrompt() compares actual token IDs before reusing anything.
    // m_kvSize records the actual KV length (including special tokens invisible in text and image embeddings) and locates the resume-decode position
    std::string m_decodedText;
    std::vector<llama_token> m_decodedTokens; // Token sequence actually written to the KV by the text-only path
    size_t      m_kvSize = 0;
    bool        m_kvHasMedia = false; // Whether the KV contains image embeddings (their token count cannot be estimated from text)
    int32_t     m_imageTokenReserve = 1280; // Conservative token budget per image used by the prompt-size estimator
};
