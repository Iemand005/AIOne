#include <llama-cpp.h>
#include <ggml-backend.h>
#include <llama-context.h>
#include <common/chat.h>

#include <algorithm>
#include <chrono>
#include <cctype>
#include <sstream>

#include "LlamaUtil.hpp"

#include "LLModel.hpp"

#ifdef _MSC_VER
#define strdup _strdup
#endif

namespace {

std::string lowerAscii(const std::string & value) {
    std::string result(value);
    for (char & c : result)
        c = static_cast<char>(std::tolower(static_cast<unsigned char>(c)));
    return result;
}

std::string trimAscii(const std::string & value) {
    size_t start = 0;
    while (start < value.size() && std::isspace(static_cast<unsigned char>(value[start]))) ++start;

    size_t end = value.size();
    while (end > start && std::isspace(static_cast<unsigned char>(value[end - 1]))) --end;

    return value.substr(start, end - start);
}

bool hasPrefix(const std::string & value, const std::string & prefix) {
    return value.size() >= prefix.size() && value.compare(0, prefix.size(), prefix) == 0;
}

std::string stripListDecoration(const std::string & line) {
    std::string result = trimAscii(line);

    while (!result.empty()) {
        unsigned char c = static_cast<unsigned char>(result[0]);
        if (std::isdigit(c) || c == '-' || c == '*' || c == '>' || c == '.') {
            result = trimAscii(result.substr(1));
            continue;
        }
        break;
    }

    return result;
}

bool isPlainReasoningLine(const std::string & line) {
    static const std::vector<std::string> prefixes = {
        "the user", "user ", "foxyz needs", "i need", "i have", "i should", "i must",
        "needs to", "need to", "have to", "should ", "must ", "keep ", "use ", "sprinkle ",
        "include ", "respond", "reply", "answer", "analyze", "persona:", "traits:",
        "language:", "formatting:", "specific constraints:", "constraint", "make sure",
        "plan", "analysis", "check", "ensure", "avoid", "do not", "don't", "goal",
        "task", "request", "first,", "second,", "third,", "finally,", "summary",
        "idea", "option", "draft", "brainstorm", "candidate", "alternative",
        "approach", "strategy", "version", "maybe", "could ", "one way",
        "response:", "final answer:"
    };

    std::string content = lowerAscii(stripListDecoration(line));
    for (const auto & prefix : prefixes)
        if (hasPrefix(content, prefix)) return true;

    return false;
}

void appendReasoning(std::string & reasoning, const std::string & extra) {
    if (extra.empty()) return;

    if (!reasoning.empty() && reasoning.back() != '\n') reasoning += '\n';
    reasoning += extra;
}

void stripTaggedReasoning(const std::string & input, std::string & output, std::string & reasoning) {
    static const std::vector<std::pair<std::string, std::string>> tags = {
        {"<think>", "</think>"},
        {"<reasoning>", "</reasoning>"}
    };

    std::string lower = lowerAscii(input);
    output.clear();
    reasoning.clear();

    size_t cursor = 0;
    while (cursor < input.size()) {
        size_t bestStart = std::string::npos;
        size_t bestOpenSize = 0;
        std::string bestClose;

        for (const auto & tag : tags) {
            size_t found = lower.find(tag.first, cursor);
            if (found != std::string::npos && found < bestStart) {
                bestStart = found;
                bestOpenSize = tag.first.size();
                bestClose = tag.second;
            }
        }

        if (bestStart == std::string::npos) {
            output.append(input, cursor, input.size() - cursor);
            break;
        }

        output.append(input, cursor, bestStart - cursor);

        size_t contentStart = bestStart + bestOpenSize;
        size_t end = lower.find(bestClose, contentStart);
        if (end == std::string::npos) {
            reasoning.append(input, contentStart, input.size() - contentStart);
            break;
        }

        reasoning.append(input, contentStart, end - contentStart);
        cursor = end + bestClose.size();
        while (cursor < input.size() && (input[cursor] == '\n' || input[cursor] == '\r')) ++cursor;
    }
}

void stripLabeledReasoningBlock(std::string & output, std::string & reasoning) {
    static const std::vector<std::string> labels = {
        "thinking process:", "thought process:", "reasoning:", "analysis:", "plan:", "thoughts:"
    };
    static const std::vector<std::string> finals = {
        "response:", "final response:", "final answer:", "answer:"
    };

    std::string lower = lowerAscii(output);
    size_t offset = 0;
    while (offset < output.size() && std::isspace(static_cast<unsigned char>(output[offset]))) ++offset;

    size_t labelSize = 0;
    for (const auto & label : labels) {
        if (lower.compare(offset, label.size(), label) == 0) {
            labelSize = label.size();
            break;
        }
    }

    if (labelSize == 0) return;

    size_t contentStart = offset + labelSize;
    size_t end = std::string::npos;
    size_t endMarkerSize = 0;
    for (const auto & finalMarker : finals) {
        size_t found = lower.find(finalMarker, contentStart);
        if (found != std::string::npos && found < end) {
            end = found;
            endMarkerSize = finalMarker.size();
        }
    }

    if (end == std::string::npos) {
        appendReasoning(reasoning, trimAscii(output));
        output.clear();
        return;
    }

    appendReasoning(reasoning, trimAscii(output.substr(contentStart, end - contentStart)));

    size_t restStart = end + endMarkerSize;
    while (restStart < output.size() && std::isspace(static_cast<unsigned char>(output[restStart]))) ++restStart;
    output = output.substr(restStart);
}

void stripPlainReasoningLines(std::string & output, std::string & reasoning) {
    std::istringstream stream(output);
    std::string line;
    std::string finalOutput;
    std::string leaked;

    while (std::getline(stream, line)) {
        std::string trimmed = trimAscii(line);
        std::string content = stripListDecoration(trimmed);
        if (content.empty()) continue;

        if (isPlainReasoningLine(content)) {
            appendReasoning(leaked, trimmed);
            continue;
        }

        if (!finalOutput.empty() || !line.empty()) {
            if (!finalOutput.empty()) finalOutput += '\n';
            finalOutput += line;
        }
    }

    output = finalOutput;
    appendReasoning(reasoning, leaked);
}

}

struct LLModel::Impl {
    llama_model_ptr model;
    llama_context_ptr context = nullptr;
    llama_sampler_ptr sampler;

    const llama_vocab *vocab = nullptr;

    std::deque<llama_seq_id> freeSeqIds;
    llama_seq_id biggestSeqId = 0;

    // TODO this method can be optimized for memory, though not too important:
    // - claim seqId (0)
    // - claim seqId (1)
    // - release seqId 0 (added to freeSeqIds)
    // - release seqId 1 (decremented biggestSeqId)
    // result: all seqIds released, but `freeSeqIds` is not empty and `biggestSeqId` is 1
    // I don't really care about this much personally but feel free to fix it
    void releaseSeqId(llama_seq_id seqId) {

        // if the seq id to be released was the last one that was claimed,
        // just decrement the last claimed seq id
        if (biggestSeqId == seqId + 1) {
            biggestSeqId--;
            return;
        }

        // this seq id was somewhere in the middle, so add it to released ids
        freeSeqIds.push_back(seqId);
    }

    void initBatch(llama_batch &batch, size_t maxBatchSize, llama_seq_id seqId){
    // note: `llama_batch_get_one` doesn't allow changing the sequence id (it's always 0)
    // another note: `llama_batch_init` mallocs memory for tokens while the vector
    // already has that memory too, so I'm gonna be a bad kitty and just set the
    // struct manually to point to the vector's data for memory efficiency
    // (it's not much but let me have my 4 kB of memory savings okay)

    if (maxBatchSize <= 0)
        throw std::runtime_error("Cannot create a batch with maximum size " + maxBatchSize);
    
    batch.n_tokens = maxBatchSize;

    // array with size `n_seq_id(maxBatchSize)`
    // each item signals the amount of `seq_id`s a token belongs to
    // in this case, always 1 (set in the loop a little further down the function)
    batch.n_seq_id = (int32_t*)llamaMalloc(sizeof(int32_t) * maxBatchSize);

    // this array is used for all items
    llama_seq_id* seqIdArray = (llama_seq_id*)llamaMalloc(sizeof(llama_seq_id));
    seqIdArray[0] = seqId;
    
    batch.seq_id = (llama_seq_id**)llamaMalloc(sizeof(llama_seq_id*) * (maxBatchSize + 1));
    for (size_t i = 0; i < maxBatchSize; ++i) {
        batch.n_seq_id[i] = 1;
        batch.seq_id[i] = seqIdArray;
    }
    batch.seq_id[maxBatchSize] = nullptr; // `llama_batch_init` does this so, so shall I
}

/**
 * Warning: you are responsible for ensuring the `batchSize` does not exceed the batch's
 * `maxBatchSize`, else you will leak memory
 * 
 * Also, DO NOT EDIT the `tokens` vector AT ALL until you call `freeBatch` because
 * it just sets the tokens pointer to the vector data
 */
void setBatch(llama_batch &batch, std::vector<llama_token> &tokens, size_t index, size_t batchSize) {
    setBatch(batch, tokens.data() + index, batchSize);
}

/**
 * Warning: you are responsible for ensuring the `batchSize` does not exceed the batch's
 * `maxBatchSize`, else you will leak memory
 */
void setBatch(llama_batch &batch, llama_token *tokensStart, size_t batchSize) {
    if (batchSize != batch.n_tokens) {
        batch.seq_id[batch.n_tokens] = batch.seq_id[0]; // reset previous nullptr seq_id to the actual seq_id
        batch.n_tokens = batchSize;
        batch.seq_id[batchSize] = nullptr; // set new last seq_id to nullptr
    }
    
    batch.token = tokensStart;
}

void freeBatch(llama_batch &batch) {
    if (batch.seq_id && batch.seq_id[0])
        llamaFree(batch.seq_id[0]); // free the one array that's reused for all other seq_id items
    if (batch.seq_id)
        llamaFree(batch.seq_id); // free the array that was holding the pointers to that one array
    if (batch.n_seq_id)
        llamaFree(batch.n_seq_id);
    batch.token = nullptr; // stop referencing the vector
}

std::vector<common_chat_msg> toCommonMessages(std::vector<Message> messages) {
        std::vector<common_chat_msg> commonMsgs(messages.size());
        
        size_t i = 0;
        for (auto &message : messages) commonMsgs[i++] = {message.role, message.content};

        return commonMsgs;
    }
};

bool LLModel::isValid(llama_context *context)  { return context == impl->context.get(); }

    llama_seq_id LLModel::claimSeqId() {
        // get the first explicitly released seq id, or a new seq id
        if (impl->freeSeqIds.empty()) {
            if (impl->biggestSeqId == 0xFFFF) throw std::runtime_error("Maximum number of sequences reached (" + std::to_string(impl->biggestSeqId) + ")");
            
            return impl->biggestSeqId++; // no explicitly released seq ids, get a new one
        }

        // a seq id somewhere in the middle was released, use that one
        llama_seq_id seqId = impl->freeSeqIds.front();
        impl->freeSeqIds.pop_front();

        return seqId;
    }

std::string LLModel::chatToPrompt(std::vector<Message> messages, bool addAss, bool enableThinking ) {
    auto commonMsgs = impl->toCommonMessages(messages);
    return applyJinjaTemplate(impl->model.get(), commonMsgs, addAss, enableThinking);
}

std::string LLModel::chatToPrompt(std::vector<Message> messages, Message &draft, bool enableThinking ) {
        messages.push_back(draft);
        auto prompt = chatToPrompt(messages, false, enableThinking);
        auto vocab = llama_model_get_vocab(impl->model.get());

        std::string eosToken = common_token_to_piece(vocab, llama_vocab_eos(vocab), true);

        string_remove_suffix(prompt, "\n");
        string_remove_suffix(prompt, eosToken);
        return prompt;
    }

    TextContext LLModel::newContext() {
        return TextContext(this, impl->context.get());
    }


LLModel::LLModel(const std::string path, const LLModelOptions &options) : impl(std::make_unique<Impl>())
{
    selectDevice(options.device);

    // init model
    llama_model_params modelParams = llama_model_default_params();
    modelParams.devices = devices.data();
    modelParams.n_gpu_layers = options.offloadLayers;
    modelParams.load_mode = options.useMmap ? LLAMA_LOAD_MODE_MMAP : LLAMA_LOAD_MODE_NONE;
    modelParams.no_host = options.noHost;
    if (options.onProgress) {
        setProgressCallback(options.onProgress);
        modelParams.progress_callback_user_data = this;
        modelParams.progress_callback = [](float progress, void *data){
            auto model = (LLModel *)data;
            auto onProgress = model->progressCallback();
            if (onProgress) onProgress(progress, 0, 0);
            return true;
        };
    }

    char *cpath = strdup(path.c_str());

    llama_model_ptr model(llama_model_load_from_file(cpath, modelParams));
    if (!model)
        throw std::runtime_error("Failed to load model");
    

    impl->model = std::move(model);
    impl->vocab = llama_model_get_vocab(impl->model.get());

    // create llama context
    if (!resetWithOptions(options))
        throw std::runtime_error("Failed to create context");
}

bool LLModel::resetWithOptions(const TextContextOptions &options) {
    if (generating) return false;

    // recreate context with new options
    // the `TextContext` class automatically throws when their
    // llama context does not match the new llama context
    llama_context_params contextParams = llama_context_default_params();
    contextParams.n_ctx = options.contextLength;
    contextParams.n_batch = std::min<uint32_t>(options.evalBatchSize, 256);
    contextParams.n_threads = options.threadCount;

    llama_context *context = llama_init_from_model(impl->model.get(), contextParams);

    if (context == nullptr)
        return false;

    impl->context.reset(context);

    return true;
}

std::vector<llama_token> LLModel::tokenize(std::string prompt, bool addSpecialTokens) {
    // first get length to allocate
    const int promptTokenLen = -llama_tokenize(impl->vocab, prompt.c_str(), prompt.size(), nullptr, 0, addSpecialTokens, true);
    std::vector<llama_token> promptTokens(promptTokenLen);

    // then write tokens into `promptTokens`
    if (llama_tokenize(impl->vocab, prompt.c_str(), prompt.size(), promptTokens.data(), promptTokenLen, addSpecialTokens, true) < 0)
    {
        throw std::runtime_error("Failed to tokenize the prompt");
    }

    return promptTokens;
}



TextGenResult LLModel::complete(
    std::shared_ptr<TextContext> textContext,
    std::vector<llama_token> &promptTokens,
    size_t cacheMissIndex,
    TextGenOptions options
) {
    generating = true;

    auto onError = [&](std::string const& message) {
      generating = false;
      throw std::runtime_error(message);
    };

    uint32_t contextWindow = llama_n_ctx(impl->context.get());
    size_t reservedTokens = std::min<size_t>(options.maxTokens > 0 ? options.maxTokens : 64, contextWindow / 2);
    size_t maxPromptTokens = contextWindow > reservedTokens ? contextWindow - reservedTokens : contextWindow;

    if (promptTokens.size() > maxPromptTokens) {
        textContext->clear();
        cacheMissIndex = 0;
        promptTokens.erase(promptTokens.begin(), promptTokens.begin() + (promptTokens.size() - maxPromptTokens));
    }

    std::vector<llama_token> fullPromptTokens = promptTokens;
    bool thinking = false;
    llama_token thinkStartToken = getToken("<think>");
    llama_token thinkEndToken = getToken("</think>");

    // Re-evaluate the last matching prompt token to restore logits before sampling.
    if (cacheMissIndex > 0) {
        --cacheMissIndex;
    }

    // cache prompt and keep only the ones that were not already in the cache
    textContext->addCache(promptTokens, cacheMissIndex);
    
    if (cacheMissIndex > 0)
        promptTokens.erase(promptTokens.begin(), promptTokens.begin() + cacheMissIndex);

#ifdef AIONE_VERBOSE
    std::cout << std::to_string(cacheMissIndex) + " cached tokens, " + std::to_string(promptTokens.size()) + " tokens to be evaluated" << std::endl;
#endif

    // init sampler with options
    llama_sampler_chain_params samplerParams = llama_sampler_chain_default_params();
    samplerParams.no_perf = false; // TODO disable?

    impl->sampler = llama_sampler_ptr(llama_sampler_chain_init(samplerParams));
    llama_sampler_chain_add(impl->sampler.get(), llama_sampler_init_min_p(options.minP, 1));
    if (options.topK >= 0)
        llama_sampler_chain_add(impl->sampler.get(), llama_sampler_init_top_k(options.topK));
    llama_sampler_chain_add(impl->sampler.get(), llama_sampler_init_temp(options.temperature));
    llama_sampler_chain_add(impl->sampler.get(), llama_sampler_init_dist(options.seed));

    auto inputEvalError = [&]() {
        return "Failed to evaluate input tokens (promptTokens=" + std::to_string(promptTokens.size()) +
               ", cacheMissIndex=" + std::to_string(cacheMissIndex) +
               ", contextWindow=" + std::to_string(contextWindow) + ")";
    };

    uint32_t maxBatchSize = std::min<uint32_t>(textContext->getBatchSize(), 256);
    
    // create a batch once and reuse it
    llama_batch batch = {}; // init pointers with nullptr (see llama_batch_get_one), the `{}` is required
    impl->initBatch(batch, maxBatchSize, textContext->getSeqId());

    auto promptEvalStart = std::chrono::steady_clock::now();
    int evalResult = 0;

    auto evaluateInputTokens = [&](std::vector<llama_token> & tokens, uint32_t batchSize) -> bool {
        if (options.onInputEval) options.onInputEval(0.0f, 0, tokens.size());

        for (size_t i = 0; i < tokens.size(); i += batchSize)
        {
            size_t remainingTokens = tokens.size() - i;
            size_t currentBatchSize = std::min(remainingTokens, (size_t)batchSize);
            impl->setBatch(batch, tokens, i, currentBatchSize);

            if (llama_model_has_encoder(impl->model.get()))
            {
                evalResult = llama_encode(impl->context.get(), batch);
                if (evalResult) return false;
            }
            else
            {
                if (remainingTokens <= batchSize)
                    break;

                evalResult = llama_decode(impl->context.get(), batch);
                if (evalResult) return false;
            }

            if (options.onInputEval) {
                size_t step = i + currentBatchSize;
                options.onInputEval((float)step / tokens.size(), step, tokens.size());
            }
        }

        return true;
    };

    if (!evaluateInputTokens(promptTokens, maxBatchSize))
    {
        textContext->clear();
        promptTokens = fullPromptTokens;
        cacheMissIndex = 0;
        maxBatchSize = std::min<uint32_t>(maxBatchSize, 64);

        if (!evaluateInputTokens(promptTokens, maxBatchSize))
            onError(inputEvalError() + " (evalResult=" + std::to_string(evalResult) + ")");

        textContext->addCache(promptTokens, promptTokens.size());
    }

    if (llama_model_has_encoder(impl->model.get()))
    {
        llama_token startTokenId = llama_model_decoder_start_token(impl->model.get());
        if (startTokenId == LLAMA_TOKEN_NULL)
            startTokenId = llama_vocab_bos(impl->vocab);

        // this batch will be processed in generation loop
        impl->setBatch(batch, &startTokenId, 1);
    }

    // context = messageContext->getContext()

    if (options.onInputEval) options.onInputEval(1.0f, promptTokens.size(), promptTokens.size());

    if (options.onGenerationStart) options.onGenerationStart();

    auto generationStart = std::chrono::steady_clock::now();
    size_t tokensGenerated = 0;
    std::string output;
    std::string reasoning;
    bool trimLeadingNewlines = false;
    int generationDecodeResult = 0;

    // allowing 0 makes it be able to use cache warming like anthropic does
    if (options.maxTokens != 0) {
        for (int generationAttempt = 0; generationAttempt < 2; ++generationAttempt)
        {
            if (generationAttempt > 0)
            {
                textContext->clear();
                promptTokens = fullPromptTokens;
                cacheMissIndex = 0;
                maxBatchSize = std::min<uint32_t>(maxBatchSize, 64);

                if (!evaluateInputTokens(promptTokens, maxBatchSize))
                    onError(inputEvalError() + " (evalResult=" + std::to_string(evalResult) + ")");

                textContext->addCache(promptTokens, promptTokens.size());

                if (llama_model_has_encoder(impl->model.get()))
                {
                    llama_token startTokenId = llama_model_decoder_start_token(impl->model.get());
                    if (startTokenId == LLAMA_TOKEN_NULL)
                        startTokenId = llama_vocab_bos(impl->vocab);

                    impl->setBatch(batch, &startTokenId, 1);
                }

                if (options.onInputEval) options.onInputEval(1.0f, promptTokens.size(), promptTokens.size());
            }

            output.clear();
            reasoning.clear();
            trimLeadingNewlines = false;
            thinking = false;
            tokensGenerated = 0;
            generationDecodeResult = 0;
            bool firstGenerationDecode = true;
            bool generationFailed = false;

            size_t pos = 0;
            size_t maxAdditionalTokens = options.maxTokens > 0 ? options.maxTokens : 10485760;
            size_t maxPos = promptTokens.size() + maxAdditionalTokens;
            output.reserve(156); // why 156? I dunno, it's yummi :3 yumymmymymyyyyyyyyy

            while (pos + batch.n_tokens < maxPos &&
                   !(options.shouldStop && options.shouldStop()))
            {
                bool isThinkTag = false;

                generationDecodeResult = llama_decode(impl->context.get(), batch);
                if (generationDecodeResult) {
                    generationFailed = true;
                    break;
                }

                if (firstGenerationDecode) {
                    generationStart = std::chrono::steady_clock::now();
                    firstGenerationDecode = false;
                }

                pos += batch.n_tokens;

                llama_token newTokenId = llama_sampler_sample(impl->sampler.get(), impl->context.get(), -1);

                if (llama_vocab_is_eog(impl->vocab, newTokenId))
                    break;

                if (newTokenId == thinkStartToken) {
                    thinking = true;
                    isThinkTag = true;
                } else if (newTokenId == thinkEndToken) {
                    thinking = false;
                    trimLeadingNewlines = true;
                    isThinkTag = true;
                }

                if (isThinkTag && options.onThinkStateChange) options.onThinkStateChange(thinking);

                if (isThinkTag) {
                    impl->setBatch(batch, &newTokenId, 1);
                    tokensGenerated++;
                    continue;
                }

                char tokenBuffer[128];
                bool outputSpecial = false;
                int tokenSize = llama_token_to_piece(impl->vocab, newTokenId, tokenBuffer, sizeof(tokenBuffer), 0, outputSpecial);
                if (tokenSize < 0)
                onError("Failed to evaluate input tokens");
                
                std::string text(tokenBuffer, tokenSize);

                if (thinking) {
                    reasoning.append(text);
                    if (options.onTokenReasoning) options.onTokenReasoning(text, true);
                } else {
                    if (trimLeadingNewlines) {
                        size_t start = 0;

                        while (start < text.size() && (text[start] == '\n' || text[start] == '\r'))
                            ++start;

                        text = text.substr(start);

                        if (!text.empty())
                            trimLeadingNewlines = false;
                    }

                    if (!text.empty()) {
                        output.append(text);
                        if (options.onToken) options.onToken(text);
                    }
                }

                impl->setBatch(batch, &newTokenId, 1);

                tokensGenerated++;
            }

            if (!generationFailed) break;
        }

        if (generationDecodeResult)
            onError("Failed to evaluate input tokens (generationDecodeResult=" + std::to_string(generationDecodeResult) + ")");
    }


    auto generationEnd = std::chrono::steady_clock::now();

    impl->freeBatch(batch);
    // llama_sampler_free(sampler.get()); important: do not free if the sampler has been added to a llama_sampler_chain (via llama_sampler_chain_add)



    const double promptEvalMs = std::chrono::duration<double, std::milli>(generationStart - promptEvalStart).count();
    const double generationMs = std::chrono::duration<double, std::milli>(generationEnd - generationStart).count();
    const double promptTokensPerSecond = promptEvalMs > 0.0
        ? static_cast<double>(promptTokens.size()) / (promptEvalMs / 1000.0)
        : 0.0;
    const double tokensPerSecond = generationMs > 0.0
        ? static_cast<double>(tokensGenerated) / (generationMs / 1000.0)
        : 0.0;

    std::string leakedReasoning;
    std::string generatedOutput = output;
    stripTaggedReasoning(generatedOutput, output, leakedReasoning);
    stripLabeledReasoningBlock(output, leakedReasoning);
    stripPlainReasoningLines(output, leakedReasoning);
    appendReasoning(reasoning, leakedReasoning);

    TextGenResult result = {
        /*tokensEvaluated = */ promptTokens.size(),
        /*tokensGenerated = */ tokensGenerated,
        /*tokensCached    = */ cacheMissIndex,
        /*output          = */ Message{Role::Assistant, output},
        Message{Role::Assistant, reasoning},
        /*promptEvalMs    = */ promptEvalMs,
        /*generationMs    = */ generationMs,
        /*promptTokensPerSecond = */ promptTokensPerSecond,
        /*tokensPerSecond = */ tokensPerSecond
    };

    //if (options.onDone) // TODO: move ondone callback to here!
    generating = false;
    return result;
}


LLModel::~LLModel()
{
  for (auto& thread : activeThreads)
    if (thread.joinable()) thread.join();
  destroy();
}
