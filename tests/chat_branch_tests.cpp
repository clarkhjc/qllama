// Model-backed integration tests for message-level KV branching. The test mirrors the call
// sequence used by the UI when regenerating a reply or editing a user message:
//   - regenerating an unchanged turn must reuse the whole KV prefix and decode 1 token
//   - editing a user message must reuse the prefix before the divergence point
//   - a normal follow-up must extend the cached conversation
// Usage: qllama_kv_tests [model.gguf]
//   or set QLLAMA_TEST_MODEL. Without a model the test exits with 77 (ctest SKIP_RETURN_CODE).
#include "chat/LlamaChat.h"

#include <atomic>
#include <cctype>
#include <cstdio>
#include <cstdlib>
#include <fstream>
#include <string>
#include <vector>

namespace {

int g_failures = 0;

void check(bool condition, const char * message) {
    if (condition) {
        std::fprintf(stderr, "ok: %s\n", message);
    } else {
        std::fprintf(stderr, "FAIL: %s\n", message);
        g_failures++;
    }
}

bool hasVisibleText(const std::string & text) {
    for (unsigned char c : text) {
        if (!std::isspace(c)) {
            return true;
        }
    }
    return false;
}

struct TurnOutcome {
    bool ok = false;
    ChatResult result;
    std::string reply;
};

// Full prompt size of a turn, derived from the KV length: context = prompt + generated (+ EOG).
// If the model stopped at n_predict without an EOG the value is one token short, which only makes
// the "branched decode is smaller" checks stricter, never looser.
int fullPromptTokens(const TurnOutcome & turn) {
    return turn.result.context_tokens - turn.result.generated_tokens - 1;
}

TurnOutcome runTurn(LlamaChat & chat, const ChatOptions & opts,
                    const std::vector<ChatMessage> & history, const char * label) {
    TurnOutcome out;
    std::atomic_bool stop{false};
    std::string err;
    out.ok = chat.chat(history, opts,
                       [&out](const std::string & piece) { out.reply += piece; },
                       stop, out.result, err);
    std::fprintf(stderr, "%-10s ok=%d prompt=%d generated=%d reply=\"%.80s\"%s%s\n",
                 label, out.ok ? 1 : 0, out.result.prompt_tokens, out.result.generated_tokens,
                 out.reply.c_str(), err.empty() ? "" : " error=", err.c_str());
    return out;
}

} // namespace

int main(int argc, char ** argv) {
    std::string modelPath;
    if (argc > 1) {
        modelPath = argv[1];
    } else if (const char * env = std::getenv("QLLAMA_TEST_MODEL")) {
        modelPath = env;
    }
    if (modelPath.empty()) {
        std::fprintf(stderr,
                     "SKIP: set QLLAMA_TEST_MODEL=<model.gguf> or pass a model path to run the "
                     "KV branch tests\n");
        return 77;
    }
    {
        std::ifstream modelFile(modelPath, std::ios::binary);
        if (!modelFile.good()) {
            std::fprintf(stderr, "FAIL: model file not found: %s\n", modelPath.c_str());
            return 1;
        }
    }

    ChatOptions opts;
    opts.n_ctx = 2048;
    opts.n_batch = 256;
    opts.n_gpu_layers = -1;
    opts.n_predict = 32;
    opts.temperature = 0.0f; // Deterministic decoding: regeneration must reproduce the same reply
    opts.top_k = 1;
    opts.top_p = 1.0f;
    opts.min_p = 0.0f;
    opts.seed = 42;

    // Some memory implementations (recurrent/hybrid models) cannot roll back a partial sequence;
    // LlamaChat then correctly falls back to a full recompute. Set this environment variable to
    // relax reuse-count assertions for those models while still checking the replies.
    const bool allowFullRecompute = std::getenv("QLLAMA_TEST_ALLOW_FULL_RECOMPUTE") != nullptr;
    auto checkExactReuse = [&](const TurnOutcome & turn, const char * message) {
        if (allowFullRecompute && turn.result.prompt_tokens == fullPromptTokens(turn)) {
            std::fprintf(stderr, "skip: %s (model cannot roll back partial KV; full recompute allowed)\n", message);
            return;
        }
        check(turn.result.prompt_tokens == 1, message);
    };
    auto checkPartialReuse = [&](const TurnOutcome & turn, const char * message) {
        if (allowFullRecompute && turn.result.prompt_tokens == fullPromptTokens(turn)) {
            std::fprintf(stderr, "skip: %s (model cannot roll back partial KV; full recompute allowed)\n", message);
            return;
        }
        check(turn.result.prompt_tokens > 0 && turn.result.prompt_tokens < fullPromptTokens(turn), message);
    };
    auto checkSameReply = [](const TurnOutcome & actual, const TurnOutcome & expected, const char * label) {
        if (actual.reply != expected.reply) {
            std::fprintf(stderr,
                         "WARN: %s: replies differ (backend numeric difference): \"%.60s\" vs \"%.60s\"\n",
                         label, actual.reply.c_str(), expected.reply.c_str());
        }
    };

    LlamaChat chat;
    std::string err;
    if (!chat.load(modelPath, opts, err)) {
        std::fprintf(stderr, "FAIL: model load failed: %s\n", err.c_str());
        return 1;
    }
    std::fprintf(stderr, "model: %s\n", chat.modelDesc().c_str());

    const ChatMessage system{"system", "You are a concise assistant. Answer in as few words as possible."};
    const ChatMessage q1{"user", "What is 1+1? Answer with one word."};
    const ChatMessage q2{"user", "What is 2+2? Answer with one word."};
    const ChatMessage q3{"user", "And 3+3? One word."};

    // 1. Cold prompt: decodes the whole prompt.
    const TurnOutcome first = runTurn(chat, opts, {system, q1}, "turn1");
    check(first.ok, "first turn must succeed");
    check(first.result.prompt_tokens > 1, "first turn must decode the whole prompt");
    check(first.result.generated_tokens > 0 && hasVisibleText(first.reply),
          "first turn must produce a reply");

    // 2. Regenerate the same turn: the prompt is a prefix of the cached text, so only the final
    //    prompt token is re-decoded (the logits of the previous generation belong to the reply).
    const TurnOutcome regenerated = runTurn(chat, opts, {system, q1}, "regenerate");
    check(regenerated.ok, "regenerating the turn must succeed");
    checkExactReuse(regenerated, "regenerating an unchanged turn must decode only the final prompt token");
    checkSameReply(regenerated, first, "deterministic regeneration");

    // 3. Edit the user message: shares the system/template prefix and diverges inside the text.
    const TurnOutcome edited = runTurn(chat, opts, {system, q2}, "edit");
    check(edited.ok, "editing the user message must succeed");
    checkPartialReuse(edited, "editing must reuse the KV prefix and decode less than the full prompt");
    check(hasVisibleText(edited.reply), "edited turn must produce a reply");

    // 4. Normal follow-up after the branch: the new prompt extends the cached conversation.
    const std::vector<ChatMessage> followUp{
        system, q2, ChatMessage{"assistant", edited.reply}, q3};
    const TurnOutcome next = runTurn(chat, opts, followUp, "follow-up");
    check(next.ok, "follow-up after a branched turn must succeed");
    checkPartialReuse(next, "follow-up must decode only the new suffix");
    check(hasVisibleText(next.reply), "follow-up must produce a reply");

    // 5. Regenerate the last reply of a multi-turn conversation.
    const TurnOutcome regeneratedLast = runTurn(chat, opts, followUp, "regen-last");
    check(regeneratedLast.ok, "regenerating the last reply must succeed");
    checkExactReuse(regeneratedLast, "regenerating the last reply must decode only the final prompt token");
    checkSameReply(regeneratedLast, next, "regenerating the last reply");

    // 6. Edit an earlier user message after several turns: the KV holds a much longer sequence
    //    now, but only the tokens after the divergence inside that message are re-decoded.
    const ChatMessage q4{"user", "What is 4+4? Answer with one word."};
    const TurnOutcome editedOld = runTurn(chat, opts, {system, q4}, "edit-old");
    check(editedOld.ok, "editing an earlier message after a long conversation must succeed");
    checkPartialReuse(editedOld, "editing an earlier message must reuse the long KV prefix");
    check(hasVisibleText(editedOld.reply), "edited earlier message must produce a reply");

    // 7. Edit to a shorter message: the new message ends before the cached text does. The prefix
    //    up to the divergence is still reused instead of recomputing the whole prompt.
    const ChatMessage q4short{"user", "4+4?"};
    const TurnOutcome editedShorter = runTurn(chat, opts, {system, q4short}, "edit-short");
    check(editedShorter.ok, "editing to a shorter message must succeed");
    checkPartialReuse(editedShorter, "editing to a shorter message must reuse the shared KV prefix");
    check(hasVisibleText(editedShorter.reply), "shorter edited message must produce a reply");

    // 8. Regenerate an earlier reply in a multi-turn cache: the prompt is a strict prefix of the
    //    cached text, so only the final prompt token is decoded and the later turn is dropped.
    const std::vector<ChatMessage> twoTurn{
        system, q4short, ChatMessage{"assistant", editedShorter.reply}, q1};
    const TurnOutcome extended = runTurn(chat, opts, twoTurn, "extend");
    check(extended.ok, "follow-up after the shorter edit must succeed");
    check(hasVisibleText(extended.reply), "follow-up after the shorter edit must produce a reply");
    const TurnOutcome regeneratedMid = runTurn(chat, opts, {system, q4short}, "regen-mid");
    check(regeneratedMid.ok, "regenerating an earlier reply in a multi-turn cache must succeed");
    checkExactReuse(regeneratedMid, "regenerating an earlier reply must decode only the final prompt token");
    checkSameReply(regeneratedMid, editedShorter, "regenerating the earlier reply");

    // 9. Edit a later message while keeping the preceding turns in the cache: the shared prefix
    //    includes the system prompt and the first exchange, with the divergence deep in the request.
    const ChatMessage q1Edited{"user", "What is 10+10? Answer with one word."};
    const std::vector<ChatMessage> editLaterHistory{
        system, q4short, ChatMessage{"assistant", editedShorter.reply}, q1Edited};
    const TurnOutcome editLater = runTurn(chat, opts, editLaterHistory, "edit-later");
    check(editLater.ok, "editing a later message must succeed");
    checkPartialReuse(editLater, "editing a later message must reuse the long KV prefix");
    check(hasVisibleText(editLater.reply), "edited later message must produce a reply");

    // 10. Full-recompute baseline: reload with a clean KV and generate the same branched requests
    //     without reuse. Differences are warnings, not failures, because batch shape can change
    //     floating-point results even when both paths are correct.
    chat.unload();
    std::string reloadErr;
    if (chat.load(modelPath, opts, reloadErr)) {
        const TurnOutcome baseEdited = runTurn(chat, opts, {system, q2}, "base-edit");
        if (baseEdited.ok && hasVisibleText(baseEdited.reply)) {
            checkSameReply(baseEdited, edited, "edited turn vs full-recompute baseline");
        }
        const TurnOutcome baseEditLater = runTurn(chat, opts, editLaterHistory, "base-edit-later");
        if (baseEditLater.ok && hasVisibleText(baseEditLater.reply)) {
            checkSameReply(baseEditLater, editLater, "edited later turn vs full-recompute baseline");
        }
    } else {
        std::fprintf(stderr, "WARN: baseline reload failed: %s\n", reloadErr.c_str());
    }

    if (g_failures == 0) {
        std::puts("qllama KV branch tests: PASS");
    }
    return g_failures == 0 ? 0 : 1;
}
