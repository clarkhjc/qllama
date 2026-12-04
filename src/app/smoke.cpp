// Smoke test (no GUI): verifies llama.cpp linking, chat template rendering and generation.
// Usage: ./qllama_smoke <model path> [prompt1] [prompt2] ... [--mmproj <path>] [--image <image> ...]
//   Multiple prompts = multi-turn conversation; with a single prompt the default
//   "Hello, introduce yourself in one sentence." is used.
//   --mmproj loads a multimodal projector; --image attaches images to the first prompt
//   (may be repeated).

#include "chat/LlamaChat.h"

#include <atomic>
#include <cstdio>
#include <cstring>
#include <string>
#include <vector>

int main(int argc, char * argv[]) {
    if (argc < 2) {
        printf("Usage: %s <model path> [prompts...] [--mmproj <path>] [--image <image>...]\n", argv[0]);
        return 1;
    }

    ChatOptions opts;
    opts.n_predict = 256;

    std::vector<std::string> prompts;
    std::vector<std::string> images;
    for (int i = 2; i < argc; i++) {
        if (std::strcmp(argv[i], "--mmproj") == 0 && i + 1 < argc) {
            opts.mmprojPath = argv[++i];
        } else if (std::strcmp(argv[i], "--image") == 0 && i + 1 < argc) {
            images.push_back(argv[++i]);
        } else {
            prompts.push_back(argv[i]);
        }
    }
    if (prompts.empty()) {
        prompts.push_back("Hello, introduce yourself in one sentence.");
    }

    LlamaChat chat;
    std::string err;
    if (!chat.load(argv[1], opts, err)) {
        printf("Failed to load: %s\n", err.c_str());
        return 1;
    }
    printf("Model: %s%s\n", chat.modelDesc().c_str(), chat.hasVision() ? " (multimodal)" : "");

    std::vector<ChatMessage> history;
    for (size_t turn = 0; turn < prompts.size(); turn++) {
        ChatMessage msg{"user", prompts[turn]};
        if (turn == 0 && !images.empty()) {
            // Image message: content = one <__media__> marker per image + the text
            for (size_t i = 0; i < images.size(); i++) {
                msg.content = "<__media__>" + msg.content;
            }
            msg.imagePaths = images;
        }

        printf("\n[turn %zu] you: %s\n", turn + 1, prompts[turn].c_str());
        history.push_back(msg);

        std::atomic_bool stop{false};
        ChatResult result;
        std::string reply;
        const bool ok = chat.chat(history, opts,
            [&reply](const std::string & s) {
                reply += s;
                fwrite(s.data(), 1, s.size(), stdout);
                fflush(stdout);
            },
            stop, result, err);

        printf("\n--- turn %zu: decoded %d tokens · generated %d tokens · %.1f tok/s ---\n",
               turn + 1, result.prompt_tokens, result.generated_tokens, result.tokens_per_sec);
        if (!ok) {
            printf("Generation failed: %s\n", err.c_str());
            return 1;
        }
        history.push_back({"assistant", reply});
    }
    return 0;
}
