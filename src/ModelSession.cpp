#include "ModelSession.hpp"

#include <cstdio>
#include <cstdlib>

#include <ggml-backend.h>

namespace AIOne {

std::string ModelSession::getGPUDeviceName() const {
    try {
        // Mirror Model::selectDevice(): prefer the discrete GPU, then the
        // integrated GPU, then an accelerator. This is the exact device the
        // model actually offloads to, so the reported name is truthful.
        ggml_backend_dev_t device = ggml_backend_dev_by_type(GGML_BACKEND_DEVICE_TYPE_GPU);
        if (!device) device = ggml_backend_dev_by_type(GGML_BACKEND_DEVICE_TYPE_IGPU);
        if (!device) device = ggml_backend_dev_by_type(GGML_BACKEND_DEVICE_TYPE_ACCEL);
        if (!device) {
            return "CPU only (no GPU backend loaded)";
        }

        const char* description = ggml_backend_dev_description(device);
        if (!description || !*description) {
            description = ggml_backend_dev_name(device);
        }

        size_t freeMem = 0;
        size_t totalMem = 0;
        ggml_backend_dev_memory(device, &freeMem, &totalMem);

        char result[512];
        if (totalMem > 0) {
            const double freeGib = static_cast<double>(freeMem) / (1024.0 * 1024.0 * 1024.0);
            const double totalGib = static_cast<double>(totalMem) / (1024.0 * 1024.0 * 1024.0);
            std::snprintf(result, sizeof(result), "%s (%.1f GiB free / %.1f GiB total)",
                          description ? description : "GPU", freeGib, totalGib);
        } else {
            std::snprintf(result, sizeof(result), "%s", description ? description : "GPU");
        }
        return result;
    } catch (const std::exception& e) {
        return std::string("GPU device query failed: ") + e.what();
    } catch (...) {
        return "GPU device query failed (unknown error)";
    }
}

bool ModelSession::loadModel(const std::string& path, const ProgressCallback& onProgress) {
    return loadModelWithOptions(path, {}, onProgress);
}

bool ModelSession::loadModelWithOptions(
    const std::string& path,
    const LoadOptions& loadOptions,
    const ProgressCallback& onProgress
) {

    std::printf("Loading model: %s\n", path.c_str());
    std::fflush(stdout);

    try {
        unloadModel();

        factory.loadBackends();

        LLModelOptions options;
        options.device = PreferredDevice::DGPU;
        options.offloadLayers = loadOptions.gpuLayers;
        options.useMmap = false;
        options.noHost = loadOptions.noHost;
        options.contextLength = loadOptions.contextLength;
        options.onProgress = onProgress;

        // Allow tuning GPU offload without a rebuild. A 12B model at full
        // offload needs more than 8 GiB of VRAM, so lower this to fit.
        if (const char* env = std::getenv("AIONE_GPU_LAYERS")) {
            options.offloadLayers = static_cast<int32_t>(std::strtol(env, nullptr, 10));
        }
        if (const char* env = std::getenv("AIONE_CONTEXT_LENGTH")) {
            const long value = std::strtol(env, nullptr, 10);
            if (value > 0) options.contextLength = static_cast<uint32_t>(value);
        }

        std::printf("GPU offload layers: %d, context length: %u\n",
                    options.offloadLayers, options.contextLength);
        std::fflush(stdout);

        model = factory.loadLLM(path, options);
        context = model->createContext();
    } catch (const std::exception& e) {
        std::printf("C++ exception: %s\n", e.what());
        std::fflush(stdout);
        throw;
    }

    std::printf("Model loaded\n");
    std::fflush(stdout);
    return true;
}

TextGenResult ModelSession::generate(
    const std::string& prompt,
    unsigned int maxTokens,
    const GenerateCallbacks& callbacks
) {
    GenerateOptions options;
    options.maxTokens = maxTokens;
    return generateWithOptions(prompt, options, callbacks);
}

TextGenResult ModelSession::generateWithOptions(
    const std::string& prompt,
    const GenerateOptions& generateOptions,
    const GenerateCallbacks& callbacks
) {
    if (!model || !context)
        throw std::runtime_error("No model loaded; call loadModel() first");

    TextGenOptions options;
    options.maxTokens = generateOptions.maxTokens;
    options.minP = generateOptions.minP;
    options.topK = generateOptions.topK;
    options.temperature = generateOptions.temperature;
    options.seed = generateOptions.seed;
    options.onToken = callbacks.onToken;
    options.onTokenReasoning = callbacks.onTokenReasoning;
    options.onInputEval = callbacks.onInputEval;
    options.onGenerationStart = callbacks.onGenerationStart;
    options.onThinkStateChange = callbacks.onThinkStateChange;
    options.shouldStop = callbacks.shouldStop;

    std::string effectivePrompt = prompt;

    if (!systemPrompt.empty()) {
        std::vector<Message> messages;
        messages.emplace_back(Role::System, systemPrompt);
        messages.emplace_back(Role::User, prompt);
        effectivePrompt = formatChatPrompt(messages);
    }

    return model->complete(context, effectivePrompt, options);
}

TextGenResult ModelSession::generateChat(
    const std::vector<Message>& messages,
    unsigned int maxTokens,
    const GenerateCallbacks& callbacks
) {
    if (!model || !context)
        throw std::runtime_error("No model loaded; call loadModel() first");

    TextGenOptions options;
    options.maxTokens = maxTokens;
    options.onToken = callbacks.onToken;
    options.onTokenReasoning = callbacks.onTokenReasoning;
    options.onInputEval = callbacks.onInputEval;
    options.onGenerationStart = callbacks.onGenerationStart;
    options.onThinkStateChange = callbacks.onThinkStateChange;
    options.shouldStop = callbacks.shouldStop;

    std::vector<Message> fullMessages;

    if (!systemPrompt.empty())
        fullMessages.emplace_back(Role::System, systemPrompt);

    for (const auto& message : messages)
        fullMessages.push_back(message);

    return model->complete(context, formatChatPrompt(fullMessages), options);
}

std::string ModelSession::formatChatPrompt(
    const std::vector<Message>& messages,
    bool addGenerationPrompt
) {
    if (!model)
        throw std::runtime_error("No model loaded; call loadModel() first");

    return model->chatToPrompt(messages, addGenerationPrompt, reasoningEnabled);
}

std::string ModelSession::formatChatDraftPrompt(
    const std::vector<Message>& messages,
    Message draft
) {
    if (!model)
        throw std::runtime_error("No model loaded; call loadModel() first");

    return model->chatToPrompt(messages, draft, reasoningEnabled);
}

void ModelSession::setSystemPrompt(const std::string& prompt) {
    systemPrompt = prompt;
}

void ModelSession::setReasoningEnabled(bool enabled) {
    reasoningEnabled = enabled;
}

void ModelSession::clearContext() {
    if (!model || !context)
        throw std::runtime_error("No model loaded; call loadModel() first");

    context->clear();
}

void ModelSession::unloadModel() {
    context.reset();
    model.reset();
}

bool ModelSession::isLoaded() const {
    return model && context;
}

}