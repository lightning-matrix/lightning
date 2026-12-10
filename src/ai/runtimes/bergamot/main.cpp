#include "ai/runtimes/bergamot/BergamotBackend.h"
#include "ai/runtimes/bergamot/TranslationEngine.h"

#include <memory>

namespace lightning::ai::bergamot {
std::unique_ptr<TranslationEngine> createBergamotEngine();
}

int main(int argc, char **argv)
{
    using namespace lightning::ai;
    return runtime::runtimeMain(
        argc, argv,
        std::make_unique<bergamot::BergamotBackend>([] {
            return bergamot::createBergamotEngine();
        }));
}
