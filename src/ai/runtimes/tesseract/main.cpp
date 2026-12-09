#include "ai/runtime/RuntimeMain.h"
#include "ai/runtimes/tesseract/TesseractBackend.h"

#include <memory>

int main(int argc, char **argv)
{
    return lightning::ai::runtime::runtimeMain(
        argc, argv,
        std::make_unique<lightning::ai::tesseract::TesseractBackend>());
}
