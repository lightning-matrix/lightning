#include "ai/runtime/RuntimeMain.h"
#include "ai/runtimes/llama/LlamaBackend.h"
#include "ai/runtimes/llama/LlamaDriver.h"

#include <memory>

int main(int argc, char **argv)
{
    return lightning::ai::runtime::runtimeMain(
        argc, argv,
        std::make_unique<lightning::ai::llama::LlamaBackend>(
            lightning::ai::llama::createLlamaDriver()));
}
