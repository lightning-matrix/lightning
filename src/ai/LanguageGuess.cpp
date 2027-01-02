#include "ai/LanguageGuess.h"

#include <QHash>
#include <QList>
#include <QRegularExpression>

#include <algorithm>
#include <array>

namespace lightning::ai {

namespace {

struct Language
{
    const char *code;
    const char *letters;
    const char *words;
};

constexpr Language kLatin[] = {
    { "cs", "ěřů",
      "a je se na že to v jsem jsi jsme jste ale jak co by pro ten ta tak si už není jen "
      "nebo když být mám máš jsou bude který která ahoj děkuji prosím dnes zítra" },
    { "de", "ß",
      "kannst mir dir mich dich hier dann oder ja nein doch mal der die das und ist nicht "
      "ich du wir ihr sie es ein eine einen einem den dem mit auf für von zu im auch aber "
      "wie was wenn noch nur schon habe hat haben bin sind war wird kann dass bitte danke "
      "heute morgen guten" },
    { "en", "",
      "if or about so get got see know think all ask me them his her which who then been "
      "had did does yes here the and is are was were to of in that it you i we they he she "
      "this with for on not have has be but what how when will would can do at from your my "
      "our just please thanks today tomorrow there" },
    { "es", "ñ¿¡",
      "puedes puede quiero cuando donde también bien sí sé eso esto ese nada todo el la los "
      "las y es que de en un una no por con para se lo como más pero muy está estoy son si "
      "ya yo tú usted nos mi hay del al qué hola gracias hoy mañana vamos" },
    { "et", "õ",
      "läheme tänan hea kus millal saab võib minu sinu sulle mulle ja on ei see et ma sa ta "
      "me te nad kui aga mis kes oli olen oled oleme ka siis veel juba väga kas seda selle "
      "mida nii tere aitäh palun täna homme" },
    { "fi", "",
      "en et emme eivät onko voi voitko voin minulle sinulle kanssa paljon hyvä kiva missä "
      "milloin koska ehkä ja on ei se että minä sinä hän me te he mutta kun niin myös oli "
      "olen olet ovat olemme mitä mikä kuka vain jo vielä tämä sen hyvää kiitos tänään "
      "huomenna moi" },
    { "fr", "œçêèù",
      "peux peut veux fait si où quand aussi bien oui non rien tout le la les et est un une "
      "des du de que qui ne pas je tu il elle nous vous ils ce cette dans pour sur avec au "
      "aux mais plus sont suis être avoir bonjour merci demain très ça" },
    { "it", "",
      "puoi può voglio quando dove anche bene sì no sono cosa così il lo la gli le e è un "
      "una di che non per con del della nel alla ma come più io tu noi ci mi si questo "
      "questa ho hai abbiamo ciao grazie oggi domani molto andiamo" },
    { "lt", "ėįųū",
      "ir yra ne kad tai aš tu mes jūs jis ji jie bet kaip kas su į iš už ar nuo dėl jau "
      "dar tik buvo bus labai šiandien rytoj labas ačiū prašau man mano mums kur kada" },
    { "lv", "āēīņļķģ",
      "un ir nav ka tas es tu mēs jūs viņš viņa bet kā kas ar no uz par vai jau vēl tikai "
      "bija būs ļoti šodien rīt sveiki paldies lūdzu man mums kur kad" },
    { "nl", "",
      "kun kunnen mij dan nu wel veel goed morgen ga weet de het een en is niet ik je jij "
      "wij we jullie zij van op te dat die met voor zijn maar ook als aan er naar heb heeft "
      "ben was wordt kan wat hoe dit nog graag bedankt vandaag gaan" },
    { "pl", "łśźżńćąę",
      "i jest nie się na że to w z do jak ale co czy ja ty my wy on ona są był była będzie "
      "tak już tylko jeszcze dla mnie mam masz cześć dziękuję proszę dzisiaj jutro bardzo" },
    { "pt", "ãõ",
      "o a os as e é que de em um uma não por com para se do da no na mais mas muito está "
      "estou são eu você nós meu minha isso como já olá obrigado obrigada hoje amanhã vamos" },
    { "sv", "å",
      "kan du mig dig här där ja nej bra inte och är det att en ett jag vi ni han hon de på "
      "för med som av till om men har var ska vad hur när så den detta bara också hej tack "
      "idag imorgon mycket" },
    { "tr", "ğış",
      "mü mu bence iyi tamam nerede zaman bana sana beni seni ve bir bu da de için ne ben "
      "sen biz siz o mi mı ama çok var yok değil ile gibi daha nasıl evet hayır şu kadar "
      "sonra merhaba teşekkürler bugün yarın lütfen olarak" },
};
constexpr int kLatinCount = int(std::size(kLatin));
constexpr qsizetype kMaxChars = 4000;

const QHash<QString, QList<int>> &wordOwners()
{
    static const auto owners = [] {
        QHash<QString, QList<int>> result;
        for (int i = 0; i < kLatinCount; ++i) {
            const auto words = QString::fromUtf8(kLatin[i].words)
                                   .split(u' ', Qt::SkipEmptyParts);
            for (const QString &word : words)
                result[word].append(i);
        }
        return result;
    }();
    return owners;
}

const std::array<QString, kLatinCount> &ownLetters()
{
    static const auto letters = [] {
        std::array<QString, kLatinCount> result;
        for (int i = 0; i < kLatinCount; ++i)
            result[size_t(i)] = QString::fromUtf8(kLatin[i].letters);
        return result;
    }();
    return letters;
}

bool containsAny(const QString &text, QStringView letters)
{
    return std::any_of(letters.begin(), letters.end(),
                       [&](QChar letter) { return text.contains(letter); });
}

QString guessLatin(const QString &text)
{
    if (containsAny(text, u"æøőăţț"))
        return {};
    static const QRegularExpression wordPattern(
        QStringLiteral("\\p{L}+"), QRegularExpression::UseUnicodePropertiesOption);
    std::array<int, kLatinCount> scores{};
    int words = 0;
    for (auto it = wordPattern.globalMatch(text); it.hasNext();) {
        const QString word = it.next().captured();
        ++words;
        const QList<int> owners = wordOwners().value(word);
        const int weight = owners.size() == 1 ? 12 : owners.size() == 2 ? 8 : 5;
        for (int owner : owners)
            scores[size_t(owner)] += weight;
        const bool umlaut = containsAny(word, u"äö");
        for (int i = 0; i < kLatinCount; ++i) {
            const QLatin1StringView code(kLatin[i].code);
            if (containsAny(word, ownLetters()[size_t(i)]))
                scores[size_t(i)] += 12;
            else if (umlaut
                     && (code == QLatin1StringView("fi") || code == QLatin1StringView("et")
                         || code == QLatin1StringView("sv") || code == QLatin1StringView("de")))
                scores[size_t(i)] += 3;
        }
    }
    const auto best = std::max_element(scores.begin(), scores.end());
    int second = 0;
    for (auto it = scores.begin(); it != scores.end(); ++it) {
        if (it != best)
            second = std::max(second, *it);
    }
    if (*best < 18 || *best * 3 < second * 4 || *best < 2 * words)
        return {};
    return QString::fromLatin1(kLatin[best - scores.begin()].code);
}

} // namespace

QString guessLanguage(const QString &source)
{
    static const QRegularExpression noise(
        QStringLiteral("https?://\\S+|[@#!]\\S+:\\S+|`[^`]*`"));
    QString text = source.left(kMaxChars);
    text.remove(noise);
    text = text.toLower();

    enum Script { Latin, Cyrillic, Hebrew, Arabic, Hangul, Kana, Han, ScriptCount };
    std::array<int, ScriptCount> counts{};
    int letters = 0;
    for (QChar ch : std::as_const(text)) {
        if (!ch.isLetter())
            continue;
        ++letters;
        switch (ch.script()) {
        case QChar::Script_Latin: ++counts[Latin]; break;
        case QChar::Script_Cyrillic: ++counts[Cyrillic]; break;
        case QChar::Script_Hebrew: ++counts[Hebrew]; break;
        case QChar::Script_Arabic: ++counts[Arabic]; break;
        case QChar::Script_Hangul: ++counts[Hangul]; break;
        case QChar::Script_Hiragana:
        case QChar::Script_Katakana: ++counts[Kana]; break;
        case QChar::Script_Han: ++counts[Han]; break;
        default: break;
        }
    }
    if (letters == 0)
        return {};
    if (counts[Kana] * 5 >= letters)
        return QStringLiteral("ja");
    const auto best = std::max_element(counts.begin(), counts.end());
    if (*best * 10 < letters * 6)
        return {};
    switch (Script(best - counts.begin())) {
    case Latin:
        return guessLatin(text);
    case Cyrillic:
        if (containsAny(text, u"іїєґ"))
            return QStringLiteral("uk");
        return containsAny(text, u"ыэё") ? QStringLiteral("ru") : QString();
    case Arabic:
        return containsAny(text, u"پچگٹڈےں") ? QString() : QStringLiteral("ar");
    case Hebrew:
        return QStringLiteral("he");
    case Hangul:
        return QStringLiteral("ko");
    case Han:
        return QStringLiteral("zh");
    default:
        return {};
    }
}

} // namespace lightning::ai
