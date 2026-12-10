// Link and run the installed Bergamot library through its public service API.

#include <cstdio>
#include <memory>
#include <string>
#include <vector>

#include "translator/parser.h"
#include "translator/response_options.h"
#include "translator/service.h"
#include "translator/translation_model.h"

int main(int argc, char **argv) {
  if (argc != 3) {
    std::fprintf(stderr, "usage: %s <model-config.yml> <expected-target>\n", argv[0]);
    return 2;
  }

  auto options = marian::bergamot::parseOptionsFromFilePath(argv[1]);
  // The pinned app supplies this; the model config does not, and the batching
  // pool aborts when max-length-break*max-length-factor exceeds it.
  options->set("mini-batch-words", 1000);
  auto model = std::make_shared<marian::bergamot::TranslationModel>(options, 1);
  marian::bergamot::BlockingService::Config serviceConfig;
  marian::bergamot::BlockingService service(serviceConfig);

  std::vector<std::string> sources{"Bonjour\n"};
  std::vector<marian::bergamot::ResponseOptions> responseOptions(1);
  auto responses = service.translateMultiple(model, std::move(sources), responseOptions);
  if (responses.size() != 1) {
    std::fprintf(stderr, "expected one response, got %zu\n", responses.size());
    return 1;
  }

  std::string got = responses.front().getTranslatedText();
  while (!got.empty() && (got.back() == '\n' || got.back() == '\r' || got.back() == ' '))
    got.pop_back();
  if (got != argv[2]) {
    std::fprintf(stderr, "expected %s, got %s\n", argv[2], got.c_str());
    return 1;
  }

  std::printf("BERGAMOT-LINK-SMOKE: PASS %s\n", got.c_str());
  return 0;
}
