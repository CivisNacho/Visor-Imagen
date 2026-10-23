#include "i18n/Strings.h"

#include <windows.h>

#include <cwctype>
#include <optional>
#include <utility>

namespace i18n {

namespace {

struct Entry {
    const wchar_t* text[size_t(Lang::Count)];
};

constexpr Entry kTexts[size_t(S::Count)] = {
#define VISOR_TEXT(id, es, en, fr, de, it, pt, zhHant, zhHans, ja, hi) {{es, en, fr, de, it, pt, zhHant, zhHans, ja, hi}},
#include "i18n/Strings.def"
#undef VISOR_TEXT
};

Lang gLang = Lang::Es;  // el original; Init lo cambia antes de crear hilos

// «es», «en-US», «fr_FR», «zh-Hant», «zh-TW»…: el idioma y, para chino, la escritura (Hant o Hans).
std::optional<Lang> FromCode(std::wstring_view code) {
    if (code.size() < 2 || (code.size() > 2 && code[2] != L'-' && code[2] != L'_'))
        return std::nullopt;
    const std::wstring name{wchar_t(std::towlower(code[0])), wchar_t(std::towlower(code[1]))};
    if (name == L"zh") {
        // Sin subetiqueta, o Hans/CN/SG: simplificado; Hant/TW/HK/MO: tradicional.
        std::wstring tag(code.size() > 3 ? code.substr(3) : std::wstring_view{});
        for (wchar_t& c : tag)
            c = wchar_t(std::towlower(c));
        const bool traditional = tag.find(L"hant") != std::wstring::npos || tag.find(L"tw") != std::wstring::npos ||
                                 tag.find(L"hk") != std::wstring::npos || tag.find(L"mo") != std::wstring::npos;
        return traditional ? Lang::ZhHant : Lang::ZhHans;
    }
    constexpr std::pair<std::wstring_view, Lang> kCodes[] = {
        {L"es", Lang::Es}, {L"en", Lang::En}, {L"fr", Lang::Fr}, {L"de", Lang::De}, {L"it", Lang::It},
        {L"pt", Lang::Pt}, {L"ja", Lang::Ja}, {L"hi", Lang::Hi},
    };
    for (const auto& [code2, lang] : kCodes)
        if (name == code2)
            return lang;
    return std::nullopt;
}

Lang FromSystem() {
    switch (PRIMARYLANGID(GetUserDefaultUILanguage())) {
    case LANG_SPANISH: return Lang::Es;
    case LANG_FRENCH: return Lang::Fr;
    case LANG_GERMAN: return Lang::De;
    case LANG_ITALIAN: return Lang::It;
    case LANG_PORTUGUESE: return Lang::Pt;
    case LANG_JAPANESE: return Lang::Ja;
    case LANG_HINDI: return Lang::Hi;
    case LANG_CHINESE:
        // Windows distingue el chino simplificado (China, Singapur) del tradicional (Taiwán, Hong Kong, Macao).
        switch (SUBLANGID(GetUserDefaultUILanguage())) {
        case SUBLANG_CHINESE_SIMPLIFIED:
        case SUBLANG_CHINESE_SINGAPORE: return Lang::ZhHans;
        default: return Lang::ZhHant;
        }
    default: return Lang::En;
    }
}

}  // namespace

void Init(std::wstring_view language) {
    if (const auto lang = FromCode(language))
        gLang = *lang;
    else
        gLang = FromSystem();
}

const wchar_t* Text(S id) {
    return kTexts[size_t(id)].text[size_t(gLang)];
}

}  // namespace i18n
