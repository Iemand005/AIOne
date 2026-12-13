#pragma once

#include <cstdint>
#include <memory>
#include <string>
#include <vector>

#include "Callbacks.h"
#include "LLModel.hpp"
#include "Message.hpp"
#include "ModelFactory.hpp"
#include "TextGenOptions.hpp"

namespace AIOne {

	using GenerateOptions = TextGenOptionsBase;

	struct LoadOptions {
		bool noHost = false;
		uint32_t contextLength = 4096;
		int32_t gpuLayers = -1;
	};

	struct GenerateCallbacks {
		TokenCallback onToken = nullptr;
		TokenReasoningCallback onTokenReasoning = nullptr;
		ProgressCallback onInputEval = nullptr;
		NotifyCallback onGenerationStart = nullptr;
		ThinkStateChangedCallback onThinkStateChange = nullptr;
		std::function<bool()> shouldStop;
	};

	class ModelSession {
	public:
		bool loadModel(
			const std::string& path,
			const ProgressCallback& onProgress = nullptr
		);
		bool loadModelWithOptions(
			const std::string& path,
			const LoadOptions& options,
			const ProgressCallback& onProgress = nullptr
		);
		TextGenResult generate(
			const std::string& prompt,
			unsigned int maxTokens = 128,
			const GenerateCallbacks& callbacks = {}
		);
		TextGenResult generateWithOptions(
			const std::string& prompt,
			const GenerateOptions& options,
			const GenerateCallbacks& callbacks = {}
		);
		TextGenResult generateChat(
			const std::vector<Message>& messages,
			unsigned int maxTokens = 128,
			const GenerateCallbacks& callbacks = {}
		);
		std::string formatChatPrompt(
			const std::vector<Message>& messages,
			bool addGenerationPrompt = true
		);
		std::string formatChatDraftPrompt(
			const std::vector<Message>& messages,
			Message draft
		);
		void setSystemPrompt(const std::string& prompt);
		void setReasoningEnabled(bool enabled);
		void clearContext();
		void unloadModel();

		bool isLoaded() const;

		// Returns a human-readable description of the compute device that will
		// be used for offloading (e.g. "NVIDIA GeForce RTX 4060 (8.0 GiB VRAM)").
		// Enumerates real Vulkan devices; falls back to a CPU description.
		std::string getGPUDeviceName() const;

	private:
		ModelFactory factory;
		LLModelPtr model;
		std::shared_ptr<TextContext> context;
		std::string systemPrompt;
		bool reasoningEnabled = false;
	};

}