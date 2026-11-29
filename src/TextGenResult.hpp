#pragma once

#include <cstdint>
#include "Message.hpp"

struct TextGenResult
{
    size_t tokensEvaluated;
    size_t tokensGenerated;
    size_t tokensCached;
    Message output;
    Message reasoning;
    double promptEvalMs;
    double generationMs;
    double promptTokensPerSecond;
    double tokensPerSecond;
};
