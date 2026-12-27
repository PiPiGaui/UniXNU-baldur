#pragma once
#include "BaldurMilLowering.h"
#include <string_view>

namespace baldur {

// false: malformed input or invalid weight storage.
// true: parsed successfully. Check Node::unsupported before execution.
// On failure, out is empty.
// allowMissingWeights=true is only for validation passes (e.g. Selector 0x11)
// where CoreML supplies MIL text without attaching weight.bin.
bool parseMil(std::string_view text, const B& weights,
              Mil& out, std::string& error,
              bool allowMissingWeights = false);

bool parseMilFiles(const std::string& modelPath,
                   const std::string& weightPath,
                   Mil& out, std::string& error);

} // namespace baldur
