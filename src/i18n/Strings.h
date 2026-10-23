#pragma once

#include <cstdint>
#include <format>
#include <string>
#include <string_view>

namespace i18n {

enum class Lang : uint8_t { Es, En, Fr, De, It, Pt, ZhHant, ZhHans, Ja, Hi, Count };

// Elige el idioma una vez, al arrancar: el código de `language` («es», «en-US», «zh-Hant»…) si se reconoce;
// si no, el idioma de visualización de Windows. Sin reconocer, inglés.
void Init(std::wstring_view language = {});

enum class S : uint16_t {
#define VISOR_TEXT(id, es, en, fr, de, it, pt, zhHant, zhHans, ja, hi) id,
#include "i18n/Strings.def"
#undef VISOR_TEXT
    Count
};

const wchar_t* Text(S id);

// Texto con marcadores «{}» (std::format) en el idioma actual.
template <class... Args>
std::wstring Format(S id, Args&&... args) {
    return std::vformat(Text(id), std::make_wformat_args(args...));
}

}  // namespace i18n
