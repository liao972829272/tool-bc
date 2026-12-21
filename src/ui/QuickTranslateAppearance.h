#pragma once
#include "core/utils/ThemeUtils.h"
#include <d2d1.h>
#include <algorithm>

namespace tools3000::ui::popup {
constexpr const wchar_t* kPopupClassName = L"Tools3000_QuickTranslatePopup";
constexpr UINT_PTR kTimerLoadingAnim = 1;
constexpr UINT_PTR kTimerCopyReset = 2;
constexpr UINT_PTR kTimerDebounce = 3;
constexpr UINT kControlIdSourceEdit = 1001;
constexpr UINT_PTR kEditSubclassId = 2001;
constexpr UINT kDebounceMs = 500;
constexpr int kMaxSourceLines = 5;
constexpr float kSourceLineHeightDip = 19.0f;
constexpr float kSourceMinHeightDip = 20.0f;
constexpr float kSourceClearAreaDip = 26.0f;

constexpr const char* kCfgQuickSourceLang = "/translate/quickSourceLang";
constexpr const char* kCfgQuickTargetLang = "/translate/quickTargetLang";

constexpr UINT kMenuIdAuto = 1000;
constexpr UINT kMenuIdLangBase = 1100;
constexpr UINT kMenuIdOpenSettings = 1200;

constexpr float kCardWidthDip = 468.0f;
constexpr float kMinCardHeightDip = 172.0f;
constexpr float kMaxCardHeightDip = 500.0f;
constexpr float kOuterPadDip = 16.0f;
constexpr float kHeaderHeightDip = 44.0f;
constexpr float kFooterHeightDip = 46.0f;
constexpr float kSectionGapDip = 10.0f;
constexpr float kCornerRadiusDip = 12.0f;
constexpr int kCursorOffsetDip = 16;
constexpr int kWorkAreaMarginDip = 12;

struct PopupPalette {
    D2D1_COLOR_F bg{};
    D2D1_COLOR_F sourceBoxBg{};
    D2D1_COLOR_F border{};
    D2D1_COLOR_F divider{};
    D2D1_COLOR_F titleText{};
    D2D1_COLOR_F sourceText{};
    D2D1_COLOR_F bodyText{};
    D2D1_COLOR_F mutedText{};
    D2D1_COLOR_F errorText{};
    D2D1_COLOR_F badgeBg{};
    D2D1_COLOR_F badgeBorder{};
    D2D1_COLOR_F badgeText{};
    D2D1_COLOR_F pillBg{};
    D2D1_COLOR_F pillBorder{};
    D2D1_COLOR_F btnBg{};
    D2D1_COLOR_F btnHoverBg{};
    D2D1_COLOR_F accent{};
    D2D1_COLOR_F accentHover{};
    D2D1_COLOR_F accentText{};
    D2D1_COLOR_F scrollTrack{};
    D2D1_COLOR_F scrollThumb{};

    static PopupPalette current() {
        const bool dark = tools3000::core::NativeThemePalette::isEffectiveDarkMode();
        const auto acc = tools3000::core::NativeThemePalette::getEffectiveAccentColorRGB();
        PopupPalette p{};
        p.accent = D2D1::ColorF(acc.r, acc.g, acc.b, 1.0f);
        p.accentHover = D2D1::ColorF(
            (std::min)(1.0f, acc.r * 1.12f + 0.04f),
            (std::min)(1.0f, acc.g * 1.12f + 0.04f),
            (std::min)(1.0f, acc.b * 1.12f + 0.04f),
            1.0f);
        p.accentText = D2D1::ColorF(1.0f, 1.0f, 1.0f, 0.98f);
        if (dark) {
            p.bg          = D2D1::ColorF(24.0f / 255.0f, 27.0f / 255.0f, 36.0f / 255.0f, 1.0f);
            p.sourceBoxBg = D2D1::ColorF(34.0f / 255.0f, 39.0f / 255.0f, 52.0f / 255.0f, 1.0f);
            p.border      = D2D1::ColorF(1.0f, 1.0f, 1.0f, 0.14f);
            p.divider     = D2D1::ColorF(1.0f, 1.0f, 1.0f, 0.09f);
            p.titleText   = D2D1::ColorF(241.0f / 255.0f, 245.0f / 255.0f, 249.0f / 255.0f, 0.96f);
            p.sourceText  = D2D1::ColorF(148.0f / 255.0f, 163.0f / 255.0f, 184.0f / 255.0f, 0.96f);
            p.bodyText    = D2D1::ColorF(248.0f / 255.0f, 250.0f / 255.0f, 252.0f / 255.0f, 0.98f);
            p.mutedText   = D2D1::ColorF(148.0f / 255.0f, 163.0f / 255.0f, 184.0f / 255.0f, 0.86f);
            p.errorText   = D2D1::ColorF(248.0f / 255.0f, 113.0f / 255.0f, 113.0f / 255.0f, 0.98f);
            p.badgeBg     = D2D1::ColorF(acc.r, acc.g, acc.b, 0.20f);
            p.badgeBorder = D2D1::ColorF(acc.r, acc.g, acc.b, 0.42f);
            p.badgeText   = D2D1::ColorF(
                (std::min)(1.0f, acc.r * 0.55f + 0.45f),
                (std::min)(1.0f, acc.g * 0.55f + 0.45f),
                (std::min)(1.0f, acc.b * 0.55f + 0.45f),
                1.0f);
            p.pillBg      = D2D1::ColorF(1.0f, 1.0f, 1.0f, 0.07f);
            p.pillBorder  = D2D1::ColorF(1.0f, 1.0f, 1.0f, 0.14f);
            p.btnBg       = D2D1::ColorF(1.0f, 1.0f, 1.0f, 0.07f);
            p.btnHoverBg  = D2D1::ColorF(1.0f, 1.0f, 1.0f, 0.15f);
            p.scrollTrack = D2D1::ColorF(1.0f, 1.0f, 1.0f, 0.06f);
            p.scrollThumb = D2D1::ColorF(1.0f, 1.0f, 1.0f, 0.26f);
        } else {
            p.bg          = D2D1::ColorF(252.0f / 255.0f, 253.0f / 255.0f, 255.0f / 255.0f, 1.0f);
            p.sourceBoxBg = D2D1::ColorF(241.0f / 255.0f, 245.0f / 255.0f, 249.0f / 255.0f, 1.0f);
            p.border      = D2D1::ColorF(15.0f / 255.0f, 23.0f / 255.0f, 42.0f / 255.0f, 0.14f);
            p.divider     = D2D1::ColorF(15.0f / 255.0f, 23.0f / 255.0f, 42.0f / 255.0f, 0.08f);
            p.titleText   = D2D1::ColorF(15.0f / 255.0f, 23.0f / 255.0f, 42.0f / 255.0f, 0.96f);
            p.sourceText  = D2D1::ColorF(71.0f / 255.0f, 85.0f / 255.0f, 105.0f / 255.0f, 0.95f);
            p.bodyText    = D2D1::ColorF(15.0f / 255.0f, 23.0f / 255.0f, 42.0f / 255.0f, 0.98f);
            p.mutedText   = D2D1::ColorF(100.0f / 255.0f, 116.0f / 255.0f, 139.0f / 255.0f, 0.90f);
            p.errorText   = D2D1::ColorF(220.0f / 255.0f, 38.0f / 255.0f, 38.0f / 255.0f, 0.96f);
            p.badgeBg     = D2D1::ColorF(acc.r, acc.g, acc.b, 0.12f);
            p.badgeBorder = D2D1::ColorF(acc.r, acc.g, acc.b, 0.32f);
            p.badgeText   = D2D1::ColorF(acc.r * 0.85f, acc.g * 0.85f, acc.b * 0.85f, 1.0f);
            p.pillBg      = D2D1::ColorF(15.0f / 255.0f, 23.0f / 255.0f, 42.0f / 255.0f, 0.05f);
            p.pillBorder  = D2D1::ColorF(15.0f / 255.0f, 23.0f / 255.0f, 42.0f / 255.0f, 0.12f);
            p.btnBg       = D2D1::ColorF(15.0f / 255.0f, 23.0f / 255.0f, 42.0f / 255.0f, 0.06f);
            p.btnHoverBg  = D2D1::ColorF(15.0f / 255.0f, 23.0f / 255.0f, 42.0f / 255.0f, 0.12f);
            p.scrollTrack = D2D1::ColorF(15.0f / 255.0f, 23.0f / 255.0f, 42.0f / 255.0f, 0.06f);
            p.scrollThumb = D2D1::ColorF(15.0f / 255.0f, 23.0f / 255.0f, 42.0f / 255.0f, 0.25f);
        }
        return p;
    }
};

}  // namespace tools3000::ui::popup
