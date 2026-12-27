#pragma once
#include "BaldurMilLowering.h"
#include <string_view>

namespace baldur {

// false: malformed input or invalid weight storage.
// true: parsed successfully. Check Node::unsupported before execution.
// On failure, out is empty.
// allowMissingWeights=true is only for validation passes (e.g. Selector 0x11)
// where CoreML supplies MIL text without attaching weight.bin.
// targetFunc optionally selects a named function in a multi-function MIL program.
bool parseMil(std::string_view text, const B& weights,
              Mil& out, std::string& error,
              bool allowMissingWeights = false,
              std::string_view targetFunc = "");

// Parse every procedure in declaration order, with per-function symbols
// and one shared weight-file index. No partial program on failure.
bool parseMilProgram(std::string_view text, const B& weights,
                     std::vector<Mil>& functions, std::string& error,
                     bool allowMissingWeights = false);

bool parseMilFiles(const std::string& modelPath,
                   const std::string& weightPath,
                   Mil& out, std::string& error);

} // namespace baldur
