#include "ai/runtime/RuntimeMain.h"
#include "ai/runtimes/whisper/WhisperBackend.h"
#include "ai/runtimes/whisper/WhisperCppEngine.h"

int main(int argc, char **argv)
{
    return lightning::ai::runtime::runtimeMain(
        argc, argv,
        std::make_unique<lightning::ai::whisper::WhisperBackend>(
            &lightning::ai::whisper::createWhisperCppEngine));
}
