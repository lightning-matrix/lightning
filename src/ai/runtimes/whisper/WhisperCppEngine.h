#pragma once

#include "ai/runtimes/whisper/WhisperEngine.h"

#include <memory>

namespace lightning::ai::whisper {

std::unique_ptr<WhisperEngine> createWhisperCppEngine();

} // namespace lightning::ai::whisper
