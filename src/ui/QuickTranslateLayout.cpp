#include "ui/QuickTranslatePopupWindow.h"
#include "ui/QuickTranslateAppearance.h"
#include "ui/QuickTranslateZhConvertHelper.h"

#include "core/config/ConfigManager.h"
#include "core/events/EventBus.h"
#include "core/events/MainThreadDispatcher.h"
#include "core/i18n/UiI18n.h"
#include "core/logger/Logger.h"
#include "core/translate/TranslateDictionaryAndTts.h"
#include "core/translate/TranslationService.h"
#include "core/utils/DragCursorUtils.h"
#include "core/utils/DpiUtils.h"
#include "core/utils/DWriteFontUtils.h"
#include "core/utils/DWriteLayoutUtils.h"
#include "core/utils/ThemeUtils.h"
#include "core/utils/TraceId.h"
#include "core/utils/UiThreadJoin.h"
#include "core/utils/WinUtils.h"

#include <shellscalingapi.h>
#include <windowsx.h>
#include <commctrl.h>

#include <algorithm>
#include <array>
#include <cctype>
#include <cmath>
#include <vector>

#pragma comment(lib, "d2d1.lib")
#pragma comment(lib, "dwrite.lib")
#pragma comment(lib, "shcore.lib")
#pragma comment(lib, "comctl32.lib")

namespace tools3000::ui {

using namespace popup;

void QuickTranslatePopupWindow::rebuildLayoutsAndResize(bool repositionAtAnchor) {
    HWND hwnd = m_hwnd.load(std::memory_order_acquire);
    if (!hwnd || !IsWindow(hwnd) || !m_dwriteFactory) {
        return;
    }

    HMONITOR mon = repositionAtAnchor
        ? MonitorFromPoint(m_anchorPt, MONITOR_DEFAULTTONEAREST)
        : MonitorFromWindow(hwnd, MONITOR_DEFAULTTONEAREST);
    if (!mon) {
        mon = MonitorFromPoint(m_anchorPt, MONITOR_DEFAULTTONEAREST);
    }
    MONITORINFO mi{};
    mi.cbSize = sizeof(mi);
    if (!mon || !GetMonitorInfoW(mon, &mi)) {
        mi.rcWork = {0, 0, GetSystemMetrics(SM_CXSCREEN), GetSystemMetrics(SM_CYSCREEN)};
    }

    const float rawScale = mon
        ? tools3000::core::WinUtils::getUiScaleForMonitor(mon)
        : tools3000::core::WinUtils::getUiScale(hwnd);
    m_dpiScale = std::clamp(
        rawScale,
        tools3000::core::dpi::MinUserUiScale,
        tools3000::core::dpi::MaxEffectiveUiScale);

    if (!m_bodyFormat) {
        rebuildTextFormats();
    }
    // 每次布局前同步输入框的字体/配色，确保 DPI 与主题变化后视觉一致
    ensureSourceEditStyling();

    const float contentWidth = kCardWidthDip - kOuterPadDip * 2.0f;

    // 1. 原文输入框高度自适应：默认 1 行，最多 5 行，超出由 EDIT 内部滚动
    const std::wstring srcWide = readSourceEditWide();
    float srcHeight = kSourceMinHeightDip;
    if (m_sourceFormat) {
        Microsoft::WRL::ComPtr<IDWriteTextLayout> measureLayout;
        if (SUCCEEDED(m_dwriteFactory->CreateTextLayout(
                srcWide.c_str(), static_cast<UINT32>(srcWide.size()),
                m_sourceFormat.Get(),
                (std::max)(40.0f, contentWidth - 9.0f - 8.0f - kSourceClearAreaDip), 4000.0f,
                measureLayout.GetAddressOf())) &&
            measureLayout) {
            DWRITE_TEXT_METRICS tm{};
            if (SUCCEEDED(measureLayout->GetMetrics(&tm))) {
                srcHeight = std::clamp(tm.height + 4.0f, kSourceMinHeightDip,
                                       kSourceLineHeightDip * static_cast<float>(kMaxSourceLines));
            }
        }
    }
    const float sourceBoxHeight = srcHeight + 14.0f;

    // 2. 主体译文/状态布局
    const PopupState st = m_state.load(std::memory_order_acquire);
    const bool zh = tools3000::core::isUiLanguageChinese();
    std::wstring bodyWide;
    if (st == PopupState::Loading) {
        if (!m_loadingStageTextUtf8.empty()) {
            bodyWide = tools3000::core::WinUtils::utf8ToWstring(m_loadingStageTextUtf8);
        } else {
            bodyWide = (zh ? std::wstring(L"正在使用 ") : std::wstring(L"Translating via ")) +
                       tools3000::core::WinUtils::utf8ToWstring(m_providerLabelUtf8) +
                       (zh ? std::wstring(L" 翻译...") : std::wstring(L"..."));
        }
    } else if (st == PopupState::Error) {
        bodyWide = tools3000::core::WinUtils::utf8ToWstring(m_errorTextUtf8);
    } else if (st == PopupState::Empty) {
        bodyWide = zh
            ? std::wstring(L"在输入框中输入文字，停止输入后自动翻译")
            : std::wstring(L"Type in the box above to translate automatically");
    } else if (st == PopupState::Pending) {
        bodyWide = zh
            ? std::wstring(L"等待输入完成，即将自动翻译...")
            : std::wstring(L"Waiting for typing to finish...");
    } else {
        bodyWide = tools3000::core::WinUtils::utf8ToWstring(m_translatedTextUtf8);
    }

    m_bodyLayout.Reset();
    float bodyNaturalHeight = 32.0f;
    if (m_bodyFormat) {
        if (SUCCEEDED(m_dwriteFactory->CreateTextLayout(
                bodyWide.c_str(), static_cast<UINT32>(bodyWide.size()),
                m_bodyFormat.Get(), contentWidth - 8.0f, 4000.0f,
                m_bodyLayout.GetAddressOf())) &&
            m_bodyLayout) {
            DWRITE_TEXT_METRICS tm{};
            if (SUCCEEDED(m_bodyLayout->GetMetrics(&tm))) {
                bodyNaturalHeight = (std::max)(26.0f, tm.height + 6.0f);
            }
        }
    }
    m_bodyContentHeight = bodyNaturalHeight;

    // 2b. 英文单词音标 + 词性释义微览行（仅命中词典时平滑展示）
    m_dictLayout.Reset();
    m_dictPreviewRect = D2D1::RectF(0.0f, 0.0f, 0.0f, 0.0f);
    float dictBoxHeight = 0.0f;
    float dictReserveHeight = 0.0f;
    if (!m_dictSummaryUtf8.empty() && m_sourceFormat) {
        const std::wstring dictWide = tools3000::core::WinUtils::utf8ToWstring(m_dictSummaryUtf8);
        if (SUCCEEDED(m_dwriteFactory->CreateTextLayout(
                dictWide.c_str(), static_cast<UINT32>(dictWide.size()),
                m_sourceFormat.Get(), contentWidth - 18.0f, 34.0f,
                m_dictLayout.GetAddressOf())) &&
            m_dictLayout) {
            DWRITE_TEXT_METRICS tm{};
            if (SUCCEEDED(m_dictLayout->GetMetrics(&tm))) {
                dictBoxHeight = std::clamp(tm.height, 16.0f, 34.0f) + 10.0f;
                dictReserveHeight = dictBoxHeight + 8.0f;
            }
        }
    }

    const float fixedChromeHeight =
        kHeaderHeightDip + kSectionGapDip + sourceBoxHeight + kSectionGapDip +
        dictReserveHeight + kFooterHeightDip + 10.0f;
    const float desiredHeightDip = std::clamp(fixedChromeHeight + bodyNaturalHeight, kMinCardHeightDip, kMaxCardHeightDip);
    const float bodyViewportH = (std::max)(44.0f, desiredHeightDip - fixedChromeHeight);

    const float bodyTopDip = kHeaderHeightDip + kSectionGapDip + sourceBoxHeight + kSectionGapDip;
    m_sourceCardRect = D2D1::RectF(
        kOuterPadDip, kHeaderHeightDip + kSectionGapDip,
        kCardWidthDip - kOuterPadDip, bodyTopDip - kSectionGapDip);
    {
        const float clearSize = 18.0f;
        const float clearCx = m_sourceCardRect.right - 10.0f - clearSize * 0.5f;
        const float clearCy = m_sourceCardRect.top + 9.0f + clearSize * 0.5f;
        m_clearSourceBtnRect = D2D1::RectF(
            clearCx - clearSize * 0.5f, clearCy - clearSize * 0.5f,
            clearCx + clearSize * 0.5f, clearCy + clearSize * 0.5f);
    }
    m_bodyViewportRect = D2D1::RectF(
        kOuterPadDip, bodyTopDip,
        kCardWidthDip - kOuterPadDip, bodyTopDip + bodyViewportH);
    if (dictBoxHeight > 0.0f) {
        const float dictTop = m_bodyViewportRect.bottom + 6.0f;
        m_dictPreviewRect = D2D1::RectF(
            kOuterPadDip, dictTop,
            kCardWidthDip - kOuterPadDip, dictTop + dictBoxHeight);
    }
    m_maxScrollY = (std::max)(0.0f, m_bodyContentHeight - bodyViewportH);
    m_scrollY = std::clamp(m_scrollY, 0.0f, m_maxScrollY);

    // 3. 顶栏交互式语种三件套（源语种下拉 + 一键互译交换 + 目标语种下拉）精确测宽布局
    const std::string srcLabelUtf8 = formatLanguagePillLabel(m_sourceLangPref, zh, false, m_detectedSourceLang);
    const std::string dstLabelUtf8 = formatLanguagePillLabel(
        m_effectiveTargetLang, zh, m_targetLangPref == "auto");
    const std::wstring srcLabelW = tools3000::core::WinUtils::utf8ToWstring(srcLabelUtf8);
    const std::wstring dstLabelW = tools3000::core::WinUtils::utf8ToWstring(dstLabelUtf8);

    constexpr float pillH = 26.0f;
    const float pillTop = (kHeaderHeightDip - pillH) * 0.5f;
    const float srcPillW = std::clamp(measureBadgeTextWidth(srcLabelW) + 26.0f, 62.0f, 118.0f);
    const float dstPillW = std::clamp(measureBadgeTextWidth(dstLabelW) + 26.0f, 62.0f, 118.0f);
    constexpr float swapW = 26.0f;
    constexpr float langGap = 5.0f;

    m_sourceLangRect = D2D1::RectF(kOuterPadDip, pillTop, kOuterPadDip + srcPillW, pillTop + pillH);
    m_swapLangRect = D2D1::RectF(
        m_sourceLangRect.right + langGap, pillTop,
        m_sourceLangRect.right + langGap + swapW, pillTop + pillH);
    m_targetLangRect = D2D1::RectF(
        m_swapLangRect.right + langGap, pillTop,
        m_swapLangRect.right + langGap + dstPillW, pillTop + pillH);

    constexpr float iconBtnSize = 26.0f;
    const float topBtnY = (kHeaderHeightDip - iconBtnSize) * 0.5f;
    m_closeBtnRect = D2D1::RectF(
        kCardWidthDip - kOuterPadDip - iconBtnSize, topBtnY,
        kCardWidthDip - kOuterPadDip, topBtnY + iconBtnSize);
    m_pinBtnRect = D2D1::RectF(
        m_closeBtnRect.left - 6.0f - iconBtnSize, topBtnY,
        m_closeBtnRect.left - 6.0f, topBtnY + iconBtnSize);
    m_headerDragRect = D2D1::RectF(m_targetLangRect.right + 4.0f, 0.0f, m_pinBtnRect.left - 4.0f, kHeaderHeightDip);
    m_providerRect = D2D1::RectF(
        m_targetLangRect.right + 10.0f, 10.0f,
        (std::max)(m_targetLangRect.right + 10.0f, m_pinBtnRect.left - 8.0f), 34.0f);

    // 4. 底栏按钮：左侧 3 枚低噪精致动作（朗读 / 收藏生词 / 展开多引擎对照窗），右侧重试与复制
    const float footerTopDip = desiredHeightDip - kFooterHeightDip;
    const float btnH = 28.0f;
    const float btnY = footerTopDip + (kFooterHeightDip - btnH) * 0.5f;
    constexpr float actionBtnSize = 28.0f;
    constexpr float actionGap = 6.0f;
    m_speakBtnRect = D2D1::RectF(
        kOuterPadDip, btnY,
        kOuterPadDip + actionBtnSize, btnY + actionBtnSize);
    m_vocabBtnRect = D2D1::RectF(
        m_speakBtnRect.right + actionGap, btnY,
        m_speakBtnRect.right + actionGap + actionBtnSize, btnY + actionBtnSize);
    m_expandBtnRect = D2D1::RectF(
        m_vocabBtnRect.right + actionGap, btnY,
        m_vocabBtnRect.right + actionGap + actionBtnSize, btnY + actionBtnSize);

    const float copyW = 104.0f;
    const float retryW = QuickTranslateZhConvertHelper::isZhConvertTargetCode(m_targetLangPref) ? 88.0f : 68.0f;
    m_copyBtnRect = D2D1::RectF(
        kCardWidthDip - kOuterPadDip - copyW, btnY,
        kCardWidthDip - kOuterPadDip, btnY + btnH);
    m_retryBtnRect = D2D1::RectF(
        m_copyBtnRect.left - 8.0f - retryW, btnY,
        m_copyBtnRect.left - 8.0f, btnY + btnH);

    const int physW = static_cast<int>(std::lround(kCardWidthDip * m_dpiScale));
    const int physH = static_cast<int>(std::lround(desiredHeightDip * m_dpiScale));
    m_clientW = physW;
    m_clientH = physH;

    RECT targetRect{};
    if (repositionAtAnchor) {
        targetRect = computePopupPlacement(m_anchorPt, physW, physH, mi.rcWork);
    } else {
        RECT curRect{};
        if (GetWindowRect(hwnd, &curRect)) {
            const int x = std::clamp(static_cast<int>(curRect.left),
                                     static_cast<int>(mi.rcWork.left) + kWorkAreaMarginDip,
                                     (std::max)(static_cast<int>(mi.rcWork.left) + kWorkAreaMarginDip,
                                                static_cast<int>(mi.rcWork.right) - physW - kWorkAreaMarginDip));
            const int y = std::clamp(static_cast<int>(curRect.top),
                                     static_cast<int>(mi.rcWork.top) + kWorkAreaMarginDip,
                                     (std::max)(static_cast<int>(mi.rcWork.top) + kWorkAreaMarginDip,
                                                static_cast<int>(mi.rcWork.bottom) - physH - kWorkAreaMarginDip));
            targetRect = RECT{x, y, x + physW, y + physH};
        } else {
            targetRect = computePopupPlacement(m_anchorPt, physW, physH, mi.rcWork);
        }
    }

    SetWindowPos(
        hwnd, HWND_TOPMOST,
        targetRect.left, targetRect.top,
        physW, physH,
        SWP_NOOWNERZORDER | SWP_SHOWWINDOW);
    tools3000::core::WinUtils::applyUniversalRoundedCorners(
        hwnd, physW, physH, static_cast<int>(std::lround(kCornerRadiusDip * m_dpiScale)));

    // 5. 将原生 EDIT 子控件贴合到原文卡片内部
    if (m_sourceEditHwnd && IsWindow(m_sourceEditHwnd)) {
        const float editLeftDip = m_sourceCardRect.left + 9.0f;
        const float editTopDip = m_sourceCardRect.top + 7.0f;
        const float editRightDip = m_sourceCardRect.right - 8.0f - kSourceClearAreaDip;
        const float editWidthDip = (std::max)(40.0f, editRightDip - editLeftDip);
        const float editHeightDip = (std::max)(kSourceMinHeightDip, srcHeight);
        const int ex = static_cast<int>(std::lround(editLeftDip * m_dpiScale));
        const int ey = static_cast<int>(std::lround(editTopDip * m_dpiScale));
        const int ew = (std::max)(1, static_cast<int>(std::lround(editWidthDip * m_dpiScale)));
        const int eh = (std::max)(1, static_cast<int>(std::lround(editHeightDip * m_dpiScale)));
        SetWindowPos(m_sourceEditHwnd, HWND_TOP, ex, ey, ew, eh, SWP_NOACTIVATE | SWP_SHOWWINDOW);
    }

    if (m_renderTarget) {
        m_renderTarget->SetDpi(96.0f * m_dpiScale, 96.0f * m_dpiScale);
        m_renderTarget->Resize(D2D1::SizeU(
            static_cast<UINT32>((std::max)(1, physW)),
            static_cast<UINT32>((std::max)(1, physH))));
    }
}

void QuickTranslatePopupWindow::render() {
    HWND hwnd = m_hwnd.load(std::memory_order_acquire);
    if (!hwnd || !IsWindow(hwnd) || m_state.load(std::memory_order_acquire) == PopupState::Hidden) {
        return;
    }
    if (!createDeviceResources() || !m_renderTarget) {
        return;
    }

    const auto palette = PopupPalette::current();
    const bool zh = tools3000::core::isUiLanguageChinese();
    const float w = static_cast<float>(m_clientW) / (std::max)(0.5f, m_dpiScale);
    const float h = static_cast<float>(m_clientH) / (std::max)(0.5f, m_dpiScale);

    m_renderTarget->BeginDraw();
    m_renderTarget->Clear(palette.bg);

    Microsoft::WRL::ComPtr<ID2D1SolidColorBrush> brush;
    m_renderTarget->CreateSolidColorBrush(palette.border, brush.GetAddressOf());
    if (!brush) {
        m_renderTarget->EndDraw();
        return;
    }

    // 1. 精致描边外框
    brush->SetColor(palette.border);
    m_renderTarget->DrawRoundedRectangle(
        D2D1::RoundedRect(D2D1::RectF(0.5f, 0.5f, w - 0.5f, h - 0.5f), kCornerRadiusDip, kCornerRadiusDip),
        brush.Get(), 1.0f);

    // 2. 顶栏交互式语言三件套：[源语种 ▾] [⇄] [目标语种 ▾]
    auto isPressedActive = [&](HitButton b) noexcept {
        return m_pressedButton == b && m_hoveredButton == b;
    };
    auto drawLangPill = [&](const D2D1_RECT_F& rc, const std::wstring& label, bool accentStyle, bool hovered, bool pressed) {
        if (pressed) {
            brush->SetColor(palette.accentHover);
        } else if (hovered) {
            brush->SetColor(palette.accent);
        } else if (accentStyle) {
            brush->SetColor(palette.badgeBg);
        } else {
            brush->SetColor(palette.pillBg);
        }
        m_renderTarget->FillRoundedRectangle(D2D1::RoundedRect(rc, 6.0f, 6.0f), brush.Get());

        brush->SetColor((hovered || pressed) ? palette.accent : (accentStyle ? palette.badgeBorder : palette.pillBorder));
        m_renderTarget->DrawRoundedRectangle(D2D1::RoundedRect(rc, 6.0f, 6.0f), brush.Get(), 1.0f);

        const D2D1_COLOR_F fg = (hovered || pressed)
            ? palette.accentText
            : (accentStyle ? palette.badgeText : palette.titleText);
        if (m_badgeFormat) {
            const D2D1_RECT_F textRc = D2D1::RectF(rc.left + 8.0f, rc.top, rc.right - 16.0f, rc.bottom);
            m_badgeFormat->SetTextAlignment(DWRITE_TEXT_ALIGNMENT_LEADING);
            brush->SetColor(fg);
            m_renderTarget->DrawTextW(
                label.c_str(), static_cast<UINT32>(label.size()),
                m_badgeFormat.Get(), textRc, brush.Get(), D2D1_DRAW_TEXT_OPTIONS_CLIP);
        }

        // 矢量向下展开小三角 (chevron)
        const float cx = rc.right - 9.5f;
        const float cy = (rc.top + rc.bottom) * 0.5f + 0.5f;
        brush->SetColor(fg);
        m_renderTarget->DrawLine(D2D1::Point2F(cx - 3.0f, cy - 1.8f), D2D1::Point2F(cx, cy + 1.5f), brush.Get(), 1.4f);
        m_renderTarget->DrawLine(D2D1::Point2F(cx, cy + 1.5f), D2D1::Point2F(cx + 3.0f, cy - 1.8f), brush.Get(), 1.4f);
    };

    const std::wstring srcLabelW = tools3000::core::WinUtils::utf8ToWstring(
        formatLanguagePillLabel(m_sourceLangPref, zh, false, m_detectedSourceLang));
    const std::wstring dstLabelW = tools3000::core::WinUtils::utf8ToWstring(
        formatLanguagePillLabel(m_effectiveTargetLang, zh, m_targetLangPref == "auto"));

    drawLangPill(m_sourceLangRect, srcLabelW, m_sourceLangPref != "auto",
                 m_hoveredButton == HitButton::SourceLang, isPressedActive(HitButton::SourceLang));

    // 2a. 中间一键互译交换按钮（矢量双向水平箭头）
    {
        const bool hovered = (m_hoveredButton == HitButton::SwapLang);
        const bool pressed = isPressedActive(HitButton::SwapLang);
        if (pressed || hovered) {
            brush->SetColor(pressed ? palette.badgeBg : palette.btnHoverBg);
            m_renderTarget->FillRoundedRectangle(D2D1::RoundedRect(m_swapLangRect, 6.0f, 6.0f), brush.Get());
        }
        const float cx = (m_swapLangRect.left + m_swapLangRect.right) * 0.5f;
        const float cy = (m_swapLangRect.top + m_swapLangRect.bottom) * 0.5f;
        brush->SetColor((hovered || pressed) ? palette.accent : palette.mutedText);
        // 上箭头向右 (->)
        m_renderTarget->DrawLine(D2D1::Point2F(cx - 5.5f, cy - 2.6f), D2D1::Point2F(cx + 5.5f, cy - 2.6f), brush.Get(), 1.4f);
        m_renderTarget->DrawLine(D2D1::Point2F(cx + 2.8f, cy - 5.0f), D2D1::Point2F(cx + 5.5f, cy - 2.6f), brush.Get(), 1.4f);
        m_renderTarget->DrawLine(D2D1::Point2F(cx + 2.8f, cy - 0.2f), D2D1::Point2F(cx + 5.5f, cy - 2.6f), brush.Get(), 1.4f);
        // 下箭头向左 (<-)
        m_renderTarget->DrawLine(D2D1::Point2F(cx + 5.5f, cy + 2.6f), D2D1::Point2F(cx - 5.5f, cy + 2.6f), brush.Get(), 1.4f);
        m_renderTarget->DrawLine(D2D1::Point2F(cx - 2.8f, cy + 0.2f), D2D1::Point2F(cx - 5.5f, cy + 2.6f), brush.Get(), 1.4f);
        m_renderTarget->DrawLine(D2D1::Point2F(cx - 2.8f, cy + 5.0f), D2D1::Point2F(cx - 5.5f, cy + 2.6f), brush.Get(), 1.4f);
    }

    drawLangPill(m_targetLangRect, dstLabelW, true,
                 m_hoveredButton == HitButton::TargetLang, isPressedActive(HitButton::TargetLang));

    // 2b. 顶栏中部：低噪微署名引擎短名 + 来源标签（兼拖拽区，悬停提亮并展示完整来源明细）
    const std::wstring sourceTag = m_fromClipboard
        ? tools3000::core::trW(L"剪贴板", L"Clipboard")
        : (m_manualInput ? tools3000::core::trW(L"输入", L"Input")
                         : tools3000::core::trW(L"划词", L"Selection"));
    const std::wstring providerWide = tools3000::core::WinUtils::utf8ToWstring(m_providerLabelUtf8) +
                                      L" · " + sourceTag;
    const float providerLeft = m_targetLangRect.right + 10.0f;
    const float providerMaxRight = (std::max)(providerLeft, m_pinBtnRect.left - 8.0f);
    const float providerMaxW = providerMaxRight - providerLeft;
    float providerHitW = providerMaxW;
    if (m_dwriteFactory && m_badgeFormat && providerMaxW > 20.0f) {
        const float measuredW = tools3000::core::measureSingleLineTextWidth(
            m_dwriteFactory.Get(), m_badgeFormat.Get(), providerWide, providerMaxW, 24.0f, providerMaxW);
        providerHitW = (std::min)(providerMaxW, std::ceil(measuredW) + 8.0f);
    }
    const D2D1_RECT_F providerRc = D2D1::RectF(
        providerLeft, 10.0f, providerLeft + providerHitW, 34.0f);
    m_providerRect = providerRc;
    if (m_badgeFormat && providerRc.right > providerRc.left + 20.0f) {
        const bool providerHovered = (m_hoveredButton == HitButton::ProviderBadge);
        m_badgeFormat->SetTextAlignment(DWRITE_TEXT_ALIGNMENT_LEADING);
        D2D1_COLOR_F provColor = providerHovered ? palette.titleText : palette.mutedText;
        provColor.a *= providerHovered ? 0.96f : 0.72f;
        brush->SetColor(provColor);
        m_renderTarget->DrawTextW(
            providerWide.c_str(), static_cast<UINT32>(providerWide.size()),
            m_badgeFormat.Get(), providerRc, brush.Get(), D2D1_DRAW_TEXT_OPTIONS_CLIP);
    }

    // 2c. 顶栏纯矢量按钮：图钉固定 + 关闭 X
    auto drawIconButtonBg = [&](const D2D1_RECT_F& rc, bool active, bool hovered, bool pressed = false) {
        if (pressed) {
            brush->SetColor(palette.badgeBg);
            m_renderTarget->FillRoundedRectangle(D2D1::RoundedRect(rc, 6.0f, 6.0f), brush.Get());
        } else if (active) {
            brush->SetColor(palette.badgeBg);
            m_renderTarget->FillRoundedRectangle(D2D1::RoundedRect(rc, 6.0f, 6.0f), brush.Get());
        } else if (hovered) {
            brush->SetColor(palette.btnHoverBg);
            m_renderTarget->FillRoundedRectangle(D2D1::RoundedRect(rc, 6.0f, 6.0f), brush.Get());
        }
    };

    drawIconButtonBg(m_pinBtnRect, m_pinned, m_hoveredButton == HitButton::Pin, isPressedActive(HitButton::Pin));
    {
        const float cx = (m_pinBtnRect.left + m_pinBtnRect.right) * 0.5f;
        const float cy = (m_pinBtnRect.top + m_pinBtnRect.bottom) * 0.5f;
        brush->SetColor(m_pinned ? palette.accent : palette.mutedText);
        m_renderTarget->DrawLine(D2D1::Point2F(cx - 4.0f, cy - 4.5f), D2D1::Point2F(cx + 4.0f, cy - 4.5f), brush.Get(), 1.5f);
        m_renderTarget->DrawLine(D2D1::Point2F(cx - 3.0f, cy - 4.5f), D2D1::Point2F(cx - 3.0f, cy + 0.5f), brush.Get(), 1.4f);
        m_renderTarget->DrawLine(D2D1::Point2F(cx + 3.0f, cy - 4.5f), D2D1::Point2F(cx + 3.0f, cy + 0.5f), brush.Get(), 1.4f);
        m_renderTarget->DrawLine(D2D1::Point2F(cx - 5.0f, cy + 0.5f), D2D1::Point2F(cx + 5.0f, cy + 0.5f), brush.Get(), 1.5f);
        m_renderTarget->DrawLine(D2D1::Point2F(cx, cy + 0.5f), D2D1::Point2F(cx, cy + 5.5f), brush.Get(), 1.6f);
    }

    drawIconButtonBg(m_closeBtnRect, false, m_hoveredButton == HitButton::Close, isPressedActive(HitButton::Close));
    {
        const float cx = (m_closeBtnRect.left + m_closeBtnRect.right) * 0.5f;
        const float cy = (m_closeBtnRect.top + m_closeBtnRect.bottom) * 0.5f;
        brush->SetColor(m_hoveredButton == HitButton::Close ? palette.titleText : palette.mutedText);
        m_renderTarget->DrawLine(D2D1::Point2F(cx - 4.5f, cy - 4.5f), D2D1::Point2F(cx + 4.5f, cy + 4.5f), brush.Get(), 1.6f);
        m_renderTarget->DrawLine(D2D1::Point2F(cx + 4.5f, cy - 4.5f), D2D1::Point2F(cx - 4.5f, cy + 4.5f), brush.Get(), 1.6f);
    }

    // 顶栏底部分割线
    brush->SetColor(palette.divider);
    m_renderTarget->DrawLine(
        D2D1::Point2F(kOuterPadDip, kHeaderHeightDip),
        D2D1::Point2F(w - kOuterPadDip, kHeaderHeightDip),
        brush.Get(), 1.0f);

    // 3. 原文可编辑卡片（仅绘制卡片背景与右侧清空按钮，文字由原生 EDIT 子控件承载）
    const D2D1_RECT_F sourceBoxRc = m_sourceCardRect;
    brush->SetColor(palette.sourceBoxBg);
    m_renderTarget->FillRoundedRectangle(D2D1::RoundedRect(sourceBoxRc, 8.0f, 8.0f), brush.Get());
    if (hasRawSourceInput()) {
        const bool clearHovered = (m_hoveredButton == HitButton::ClearSource);
        if (clearHovered) {
            brush->SetColor(palette.btnHoverBg);
            m_renderTarget->FillEllipse(
                D2D1::Ellipse(
                    D2D1::Point2F((m_clearSourceBtnRect.left + m_clearSourceBtnRect.right) * 0.5f,
                                  (m_clearSourceBtnRect.top + m_clearSourceBtnRect.bottom) * 0.5f),
                    10.0f, 10.0f),
                brush.Get());
        }
        const float ccx = (m_clearSourceBtnRect.left + m_clearSourceBtnRect.right) * 0.5f;
        const float ccy = (m_clearSourceBtnRect.top + m_clearSourceBtnRect.bottom) * 0.5f;
        brush->SetColor(clearHovered ? palette.titleText : palette.mutedText);
        const float r = 3.6f;
        m_renderTarget->DrawLine(D2D1::Point2F(ccx - r, ccy - r), D2D1::Point2F(ccx + r, ccy + r), brush.Get(), 1.5f);
        m_renderTarget->DrawLine(D2D1::Point2F(ccx + r, ccy - r), D2D1::Point2F(ccx - r, ccy + r), brush.Get(), 1.5f);
    }

    // 4. 译文 / 加载态 / 错误态主区域（带裁剪滚动、纯矢量加载旋转圆弧与细圆角滚动条）
    const PopupState st = m_state.load(std::memory_order_acquire);
    if (m_bodyLayout) {
        m_renderTarget->PushAxisAlignedClip(m_bodyViewportRect, D2D1_ANTIALIAS_MODE_PER_PRIMITIVE);
        float bodyTextLeft = m_bodyViewportRect.left + 2.0f;
        if (st == PopupState::Loading && m_d2dFactory) {
            const float sr = 6.5f;
            const float scx = m_bodyViewportRect.left + 10.0f;
            const float scy = m_bodyViewportRect.top + 11.5f;
            const float sw = 1.8f;
            brush->SetColor(palette.scrollTrack);
            m_renderTarget->DrawEllipse(D2D1::Ellipse(D2D1::Point2F(scx, scy), sr, sr), brush.Get(), sw);
            constexpr float kPi = 3.14159265f;
            const float a0 = static_cast<float>(m_loadingFrame) * 0.34f;
            const float a1 = a0 + 1.45f * kPi;
            Microsoft::WRL::ComPtr<ID2D1PathGeometry> arcGeo;
            if (SUCCEEDED(m_d2dFactory->CreatePathGeometry(arcGeo.GetAddressOf())) && arcGeo) {
                Microsoft::WRL::ComPtr<ID2D1GeometrySink> sink;
                if (SUCCEEDED(arcGeo->Open(sink.GetAddressOf())) && sink) {
                    sink->BeginFigure(D2D1::Point2F(scx + sr * std::cos(a0), scy + sr * std::sin(a0)),
                                      D2D1_FIGURE_BEGIN_HOLLOW);
                    sink->AddArc(D2D1::ArcSegment(
                        D2D1::Point2F(scx + sr * std::cos(a1), scy + sr * std::sin(a1)),
                        D2D1::SizeF(sr, sr), 0.0f,
                        D2D1_SWEEP_DIRECTION_CLOCKWISE, D2D1_ARC_SIZE_LARGE));
                    sink->EndFigure(D2D1_FIGURE_END_OPEN);
                    if (SUCCEEDED(sink->Close())) {
                        brush->SetColor(palette.accent);
                        m_renderTarget->DrawGeometry(arcGeo.Get(), brush.Get(), sw);
                    }
                }
            }
            bodyTextLeft = m_bodyViewportRect.left + 24.0f;
        }
        if (st == PopupState::Error) {
            brush->SetColor(palette.errorText);
        } else if (st == PopupState::Loading) {
            brush->SetColor(palette.mutedText);
        } else {
            brush->SetColor(palette.bodyText);
        }
        m_renderTarget->DrawTextLayout(
            D2D1::Point2F(bodyTextLeft, m_bodyViewportRect.top - m_scrollY),
            m_bodyLayout.Get(), brush.Get(), D2D1_DRAW_TEXT_OPTIONS_CLIP);
        m_renderTarget->PopAxisAlignedClip();
    }

    if (m_maxScrollY > 1.0f) {
        const float trackH = m_bodyViewportRect.bottom - m_bodyViewportRect.top;
        const float thumbH = (std::max)(24.0f, trackH * (trackH / (std::max)(trackH, m_bodyContentHeight)));
        const float thumbY = m_bodyViewportRect.top + (m_scrollY / m_maxScrollY) * (trackH - thumbH);
        const D2D1_RECT_F trackRc = D2D1::RectF(
            m_bodyViewportRect.right - 4.0f, m_bodyViewportRect.top,
            m_bodyViewportRect.right, m_bodyViewportRect.bottom);
        const D2D1_RECT_F thumbRc = D2D1::RectF(
            m_bodyViewportRect.right - 4.0f, thumbY,
            m_bodyViewportRect.right, thumbY + thumbH);
        brush->SetColor(palette.scrollTrack);
        m_renderTarget->FillRoundedRectangle(D2D1::RoundedRect(trackRc, 2.0f, 2.0f), brush.Get());
        brush->SetColor(palette.scrollThumb);
        m_renderTarget->FillRoundedRectangle(D2D1::RoundedRect(thumbRc, 2.0f, 2.0f), brush.Get());
    }

    // 4b. 英文单词音标 + 词性释义微览胶囊（独立展示在译文下方、底栏上方）
    if (m_dictLayout && m_dictPreviewRect.bottom > m_dictPreviewRect.top + 4.0f) {
        brush->SetColor(palette.sourceBoxBg);
        m_renderTarget->FillRoundedRectangle(D2D1::RoundedRect(m_dictPreviewRect, 7.0f, 7.0f), brush.Get());
        brush->SetColor(palette.pillBorder);
        m_renderTarget->DrawRoundedRectangle(D2D1::RoundedRect(m_dictPreviewRect, 7.0f, 7.0f), brush.Get(), 1.0f);
        brush->SetColor(palette.sourceText);
        m_renderTarget->PushAxisAlignedClip(m_dictPreviewRect, D2D1_ANTIALIAS_MODE_PER_PRIMITIVE);
        m_renderTarget->DrawTextLayout(
            D2D1::Point2F(m_dictPreviewRect.left + 9.0f, m_dictPreviewRect.top + 5.0f),
            m_dictLayout.Get(), brush.Get(), D2D1_DRAW_TEXT_OPTIONS_CLIP);
        m_renderTarget->PopAxisAlignedClip();
    }

    // 5. 底栏分割线 + 左侧动作按钮（朗读 / 生词本 / 展开多引擎窗）+ 提示 + 重试 & 复制按钮
    const float footerTop = h - kFooterHeightDip;
    brush->SetColor(palette.divider);
    m_renderTarget->DrawLine(
        D2D1::Point2F(kOuterPadDip, footerTop),
        D2D1::Point2F(w - kOuterPadDip, footerTop),
        brush.Get(), 1.0f);

    // 5a. TTS 朗读纯矢量按钮（扬声器 + 双声波）
    drawIconButtonBg(m_speakBtnRect, false, m_hoveredButton == HitButton::Speak, isPressedActive(HitButton::Speak));
    {
        const float cx = (m_speakBtnRect.left + m_speakBtnRect.right) * 0.5f;
        const float cy = (m_speakBtnRect.top + m_speakBtnRect.bottom) * 0.5f;
        brush->SetColor(m_hoveredButton == HitButton::Speak ? palette.accent : palette.mutedText);
        if (m_d2dFactory) {
            Microsoft::WRL::ComPtr<ID2D1PathGeometry> spkGeo;
            if (SUCCEEDED(m_d2dFactory->CreatePathGeometry(spkGeo.GetAddressOf())) && spkGeo) {
                Microsoft::WRL::ComPtr<ID2D1GeometrySink> sink;
                if (SUCCEEDED(spkGeo->Open(sink.GetAddressOf())) && sink) {
                    sink->BeginFigure(D2D1::Point2F(cx - 6.0f, cy - 2.4f), D2D1_FIGURE_BEGIN_FILLED);
                    sink->AddLine(D2D1::Point2F(cx - 3.0f, cy - 2.4f));
                    sink->AddLine(D2D1::Point2F(cx + 0.5f, cy - 5.4f));
                    sink->AddLine(D2D1::Point2F(cx + 0.5f, cy + 5.4f));
                    sink->AddLine(D2D1::Point2F(cx - 3.0f, cy + 2.4f));
                    sink->AddLine(D2D1::Point2F(cx - 6.0f, cy + 2.4f));
                    sink->EndFigure(D2D1_FIGURE_END_CLOSED);
                    if (SUCCEEDED(sink->Close())) {
                        m_renderTarget->DrawGeometry(spkGeo.Get(), brush.Get(), 1.4f);
                    }
                }
            }
            // 两道声波弧
            auto drawWave = [&](float r) {
                Microsoft::WRL::ComPtr<ID2D1PathGeometry> arcGeo;
                if (SUCCEEDED(m_d2dFactory->CreatePathGeometry(arcGeo.GetAddressOf())) && arcGeo) {
                    Microsoft::WRL::ComPtr<ID2D1GeometrySink> sink;
                    if (SUCCEEDED(arcGeo->Open(sink.GetAddressOf())) && sink) {
                        const float dx = r * 0.65f;
                        const float dy = r * 0.76f;
                        sink->BeginFigure(D2D1::Point2F(cx + 1.4f + dx * 0.4f, cy - dy), D2D1_FIGURE_BEGIN_HOLLOW);
                        sink->AddArc(D2D1::ArcSegment(
                            D2D1::Point2F(cx + 1.4f + dx * 0.4f, cy + dy),
                            D2D1::SizeF(r, r), 0.0f,
                            D2D1_SWEEP_DIRECTION_CLOCKWISE, D2D1_ARC_SIZE_SMALL));
                        sink->EndFigure(D2D1_FIGURE_END_OPEN);
                        if (SUCCEEDED(sink->Close())) {
                            m_renderTarget->DrawGeometry(arcGeo.Get(), brush.Get(), 1.35f);
                        }
                    }
                }
            };
            drawWave(3.2f);
            drawWave(5.6f);
        }
    }

    // 5b. 生词本收藏星标按钮（已收藏呈暖金实心星标）
    {
        const D2D1_COLOR_F warmGold = D2D1::ColorF(245.0f / 255.0f, 158.0f / 255.0f, 11.0f / 255.0f, 1.0f);
        const D2D1_COLOR_F warmGoldBg = D2D1::ColorF(245.0f / 255.0f, 158.0f / 255.0f, 11.0f / 255.0f, 0.16f);
        if (m_isSavedInVocab) {
            brush->SetColor(warmGoldBg);
            m_renderTarget->FillRoundedRectangle(D2D1::RoundedRect(m_vocabBtnRect, 6.0f, 6.0f), brush.Get());
        } else if (m_hoveredButton == HitButton::ToggleVocab) {
            brush->SetColor(palette.btnHoverBg);
            m_renderTarget->FillRoundedRectangle(D2D1::RoundedRect(m_vocabBtnRect, 6.0f, 6.0f), brush.Get());
        }
        if (m_d2dFactory) {
            const float cx = (m_vocabBtnRect.left + m_vocabBtnRect.right) * 0.5f;
            const float cy = (m_vocabBtnRect.top + m_vocabBtnRect.bottom) * 0.5f + 0.3f;
            constexpr float kOuterR = 6.2f;
            constexpr float kInnerR = 2.75f;
            constexpr float kPi = 3.14159265f;
            Microsoft::WRL::ComPtr<ID2D1PathGeometry> starGeo;
            if (SUCCEEDED(m_d2dFactory->CreatePathGeometry(starGeo.GetAddressOf())) && starGeo) {
                Microsoft::WRL::ComPtr<ID2D1GeometrySink> sink;
                if (SUCCEEDED(starGeo->Open(sink.GetAddressOf())) && sink) {
                    for (int i = 0; i < 10; ++i) {
                        const float rad = -kPi * 0.5f + static_cast<float>(i) * (kPi / 5.0f);
                        const float r = (i % 2 == 0) ? kOuterR : kInnerR;
                        const D2D1_POINT_2F pt = D2D1::Point2F(cx + r * std::cos(rad), cy + r * std::sin(rad));
                        if (i == 0) {
                            sink->BeginFigure(pt, D2D1_FIGURE_BEGIN_FILLED);
                        } else {
                            sink->AddLine(pt);
                        }
                    }
                    sink->EndFigure(D2D1_FIGURE_END_CLOSED);
                    if (SUCCEEDED(sink->Close())) {
                        if (m_isSavedInVocab) {
                            brush->SetColor(warmGold);
                            m_renderTarget->FillGeometry(starGeo.Get(), brush.Get());
                            m_renderTarget->DrawGeometry(starGeo.Get(), brush.Get(), 1.1f);
                        } else {
                            brush->SetColor(m_hoveredButton == HitButton::ToggleVocab ? warmGold : palette.mutedText);
                            m_renderTarget->DrawGeometry(starGeo.Get(), brush.Get(), 1.35f);
                        }
                    }
                }
            }
        }
    }

    // 5c. 展开至独立多引擎翻译窗按钮（方框 + 右上外展箭头）
    drawIconButtonBg(m_expandBtnRect, false, m_hoveredButton == HitButton::OpenFullWindow, isPressedActive(HitButton::OpenFullWindow));
    {
        const float cx = (m_expandBtnRect.left + m_expandBtnRect.right) * 0.5f;
        const float cy = (m_expandBtnRect.top + m_expandBtnRect.bottom) * 0.5f;
        brush->SetColor(m_hoveredButton == HitButton::OpenFullWindow ? palette.accent : palette.mutedText);
        // 左侧/底侧窗口外框
        m_renderTarget->DrawLine(D2D1::Point2F(cx - 5.2f, cy - 5.2f), D2D1::Point2F(cx - 0.8f, cy - 5.2f), brush.Get(), 1.4f);
        m_renderTarget->DrawLine(D2D1::Point2F(cx - 5.2f, cy - 5.2f), D2D1::Point2F(cx - 5.2f, cy + 5.2f), brush.Get(), 1.4f);
        m_renderTarget->DrawLine(D2D1::Point2F(cx - 5.2f, cy + 5.2f), D2D1::Point2F(cx + 5.2f, cy + 5.2f), brush.Get(), 1.4f);
        m_renderTarget->DrawLine(D2D1::Point2F(cx + 5.2f, cy + 5.2f), D2D1::Point2F(cx + 5.2f, cy + 0.8f), brush.Get(), 1.4f);
        // 右上角外指箭头
        m_renderTarget->DrawLine(D2D1::Point2F(cx - 0.5f, cy + 0.5f), D2D1::Point2F(cx + 5.4f, cy - 5.4f), brush.Get(), 1.45f);
        m_renderTarget->DrawLine(D2D1::Point2F(cx + 1.4f, cy - 5.4f), D2D1::Point2F(cx + 5.4f, cy - 5.4f), brush.Get(), 1.45f);
        m_renderTarget->DrawLine(D2D1::Point2F(cx + 5.4f, cy - 5.4f), D2D1::Point2F(cx + 5.4f, cy - 1.4f), brush.Get(), 1.45f);
    }

    if (m_badgeFormat) {
        std::wstring hint;
        if (m_hoveredButton == HitButton::Speak) {
            hint = tools3000::core::trWCstrFor(zh, L"朗读发音", L"Read aloud");
        } else if (m_hoveredButton == HitButton::ToggleVocab) {
            hint = m_isSavedInVocab
                ? tools3000::core::trWCstrFor(zh, L"移出生词本", L"Remove from vocabulary")
                : tools3000::core::trWCstrFor(zh, L"收藏到生词本", L"Save to vocabulary");
        } else if (m_hoveredButton == HitButton::OpenFullWindow) {
            hint = tools3000::core::trWCstrFor(zh, L"展开至多引擎对照窗", L"Open multi-engine window");
        } else {
            hint = zh ? L"Enter 翻译 · Shift+Enter 换行" : L"Enter · Shift+Enter";
        }
        m_badgeFormat->SetTextAlignment(DWRITE_TEXT_ALIGNMENT_LEADING);
        brush->SetColor(palette.mutedText);
        m_renderTarget->DrawTextW(
            hint.c_str(), static_cast<UINT32>(hint.size()),
            m_badgeFormat.Get(),
            D2D1::RectF(m_expandBtnRect.right + 8.0f, footerTop, m_retryBtnRect.left - 8.0f, h),
            brush.Get(), D2D1_DRAW_TEXT_OPTIONS_CLIP);
    }

    const bool isZhMode = !m_manualInput && QuickTranslateZhConvertHelper::isZhConvertTargetCode(m_targetLangPref);
    if (st == PopupState::Ready || st == PopupState::Error || st == PopupState::Empty || st == PopupState::Pending) {
        brush->SetColor(isPressedActive(HitButton::Retry) ? palette.badgeBg
            : (m_hoveredButton == HitButton::Retry ? palette.btnHoverBg : palette.btnBg));
        m_renderTarget->FillRoundedRectangle(D2D1::RoundedRect(m_retryBtnRect, 6.0f, 6.0f), brush.Get());
        if (m_btnFormat) {
            const std::wstring retryLabel = (isZhMode && st == PopupState::Ready)
                ? tools3000::core::trWCstrFor(zh, L"替换原文", L"Replace Text")
                : (zh ? L"翻译" : L"Translate");
            brush->SetColor(palette.titleText);
            m_renderTarget->DrawTextW(
                retryLabel.c_str(), static_cast<UINT32>(retryLabel.size()),
                m_btnFormat.Get(), m_retryBtnRect, brush.Get());
        }
    }

    if (st == PopupState::Ready) {
        brush->SetColor(m_hoveredButton == HitButton::Copy ? palette.accentHover : palette.accent);
        m_renderTarget->FillRoundedRectangle(D2D1::RoundedRect(m_copyBtnRect, 6.0f, 6.0f), brush.Get());
        if (m_btnFormat) {
            const std::wstring copyLabel = m_copiedFeedbackActive
                ? (zh ? L"已复制" : L"Copied")
                : (isZhMode ? tools3000::core::trWCstrFor(zh, L"复制结果", L"Copy Result")
                            : (zh ? L"复制译文" : L"Copy Result"));
            brush->SetColor(palette.accentText);
            m_renderTarget->DrawTextW(
                copyLabel.c_str(), static_cast<UINT32>(copyLabel.size()),
                m_btnFormat.Get(), m_copyBtnRect, brush.Get());
        }
    }

    const HRESULT hr = m_renderTarget->EndDraw();
    if (hr == D2DERR_RECREATE_TARGET) {
        discardDeviceResources();
    }
}

}  // namespace tools3000::ui
