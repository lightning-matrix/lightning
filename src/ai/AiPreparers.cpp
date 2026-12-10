#include "ai/AiPreparers.h"

#include "ai/AiController.h"

#if __has_include("ai/TranscriptionPreparer.h")
#include "ai/TranscriptionPreparer.h"
#define LIGHTNING_AI_HAS_TRANSCRIPTION_PREPARER 1
#endif
#if __has_include("ai/OcrPreparer.h")
#include "ai/OcrPreparer.h"
#define LIGHTNING_AI_HAS_OCR_PREPARER 1
#endif
#if __has_include("ai/TranslationPreparer.h")
#include "ai/TranslationPreparer.h"
#define LIGHTNING_AI_HAS_TRANSLATION_PREPARER 1
#endif

#include <memory>

namespace lightning::ai {

void registerAvailablePreparers(AiController &controller,
                                const PreparerContext &context)
{
#ifdef LIGHTNING_AI_HAS_TRANSCRIPTION_PREPARER
    if (auto preparer = createTranscriptionPreparer(context))
        controller.registerPreparer(Capability::Transcription, std::move(preparer));
#endif
#ifdef LIGHTNING_AI_HAS_OCR_PREPARER
    if (auto preparer = createOcrPreparer(context))
        controller.registerPreparer(Capability::Ocr, std::move(preparer));
#endif
#ifdef LIGHTNING_AI_HAS_TRANSLATION_PREPARER
    if (auto preparer = createTranslationPreparer(context))
        controller.registerPreparer(Capability::Translation, std::move(preparer));
#endif
}

} // namespace lightning::ai
