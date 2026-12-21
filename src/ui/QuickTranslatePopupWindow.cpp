// ─────────────────────────────────────────────────────────────────────────────
// QuickTranslatePopupWindow.cpp — 全局划词与剪贴板轻量原生翻译浮窗实现
// ─────────────────────────────────────────────────────────────────────────────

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

namespace {

using namespace popup;

struct LangMenuEntry {
    const char* code;
    const wchar_t* zhShort;
    const wchar_t* zhMenu;
    const wchar_t* enShort;
    const wchar_t* enMenu;
};

// 全平台统一 10 语种目录（与 InPlaceTranslateCard.tsx 单一事实源对齐）
constexpr std::array<LangMenuEntry, 10> kSupportedLanguages = {{
    {"zh-CN", L"简中", L"简体中文",           L"ZH-CN", L"Chinese (Simplified)"},
    {"zh-TW", L"繁中", L"繁體中文",           L"ZH-TW", L"Chinese (Traditional)"},
    {"en",    L"英语", L"英语 (English)",     L"EN",    L"English"},
    {"ja",    L"日语", L"日语 (日本語)",       L"JA",    L"Japanese (日本語)"},
    {"ko",    L"韩语", L"韩语 (한국어)",       L"KO",    L"Korean (한국어)"},
    {"fr",    L"法语", L"法语 (Français)",    L"FR",    L"French (Français)"},
    {"de",    L"德语", L"德语 (Deutsch)",     L"DE",    L"German (Deutsch)"},
    {"es",    L"西语", L"西班牙语 (Español)",  L"ES",    L"Spanish (Español)"},
    {"ru",    L"俄语", L"俄语 (Русский)",     L"RU",    L"Russian (Русский)"},
    {"pt-BR", L"葡语", L"葡萄牙语 (Português)", L"PT",   L"Portuguese (Português)"},
}};

const LangMenuEntry* findLangEntry(std::string_view raw) noexcept {
    const std::string canon = tools3000::core::translate::TranslationService::canonicalizeLanguageCode(raw);
    for (const auto& entry : kSupportedLanguages) {
        if (canon == entry.code) {
            return &entry;
        }
    }
    return nullptr;
}

constexpr bool pointInD2DRect(const D2D1_RECT_F& rc, float x, float y) noexcept {
    return x >= rc.left && x <= rc.right && y >= rc.top && y <= rc.bottom;
}

std::string toUpperAscii(std::string_view text) {
    std::string out;
    out.reserve(text.size());
    for (unsigned char ch : text) {
        out.push_back(static_cast<char>(std::toupper(ch)));
    }
    return out;
}

std::string shortLangCode(std::string_view raw) {
    const std::string canon = tools3000::core::translate::TranslationService::canonicalizeLanguageCode(raw);
    if (canon.empty() || canon == "auto") return "AUTO";
    if (canon == "zh-CN") return "ZH";
    if (canon == "zh-TW") return "ZH-TW";
    if (canon == "pt-BR") return "PT";
    const size_t dash = canon.find('-');
    return toUpperAscii(dash == std::string::npos ? std::string_view(canon) : std::string_view(canon).substr(0, dash));
}

std::string formatUserFacingError(const tools3000::core::translate::TranslationBatchResult& res) {
    const bool zh = tools3000::core::isUiLanguageChinese();
    if (res.errorCode == "auth_failed") {
        return zh
            ? "翻译鉴权失败，请检查设置页中的 API Key 或额度。"
            : "Translation authentication failed. Please check your API key or quota in Settings.";
    }
    if (res.errorCode == "rate_limited") {
        return zh
            ? "当前翻译接口触发了频率限制，请稍后重试或切换其他翻译引擎。"
            : "Translation provider rate limit reached. Please retry shortly or switch provider.";
    }
    if (res.errorCode == "missing_api_key") {
        return zh
            ? "当前所选翻译服务尚未配置 API Key，请前往设置页填写或切换至免费通道。"
            : "API key is missing for the selected provider. Configure it in Settings or switch to a free channel.";
    }
    if (res.errorCode == "network") {
        return zh
            ? "网络连接超时或不可达，请检查网络代理后点击重试。"
            : "Network request timed out or unreachable. Check your network/proxy and retry.";
    }
    if (!res.errorDetail.empty()) {
        return (zh ? "翻译请求失败 (" : "Translation failed (") + res.errorDetail + ")";
    }
    return zh ? "翻译服务暂时不可用，请点击重试。" : "Translation service temporarily unavailable. Click Retry.";
}

}  // namespace

QuickTranslatePopupWindow& QuickTranslatePopupWindow::instance() {
    static QuickTranslatePopupWindow inst;
    return inst;
}

QuickTranslatePopupWindow::~QuickTranslatePopupWindow() {
    shutdown();
}

std::string QuickTranslatePopupWindow::sanitizeAndTrimInput(std::string_view rawUtf8, size_t maxCodePoints) {
    const auto first = rawUtf8.find_first_not_of(" \t\r\n\f\v");
    if (first == std::string_view::npos) {
        return {};
    }
    const auto last = rawUtf8.find_last_not_of(" \t\r\n\f\v");
    std::string trimmed(rawUtf8.substr(first, last - first + 1));

    // 统一换行为 \n，压缩连续多余空行
    std::string normalized;
    normalized.reserve(trimmed.size());
    for (size_t i = 0; i < trimmed.size(); ++i) {
        if (trimmed[i] == '\r') {
            if (i + 1 < trimmed.size() && trimmed[i + 1] == '\n') {
                ++i;
            }
            normalized.push_back('\n');
        } else {
            normalized.push_back(trimmed[i]);
        }
    }

    std::wstring wide = tools3000::core::WinUtils::utf8ToWstring(normalized);
    if (wide.size() > maxCodePoints) {
        size_t cut = maxCodePoints;
        if (cut > 0 && wide[cut - 1] >= 0xD800 && wide[cut - 1] <= 0xDBFF) {
            --cut;
        }
        wide.resize(cut);
        return tools3000::core::WinUtils::wstringToUtf8(wide);
    }
    return normalized;
}

RECT QuickTranslatePopupWindow::computePopupPlacement(
    POINT anchorPt, int popupW, int popupH, const RECT& workArea) noexcept {
    const int safeW = (std::max)(1, popupW);
    const int safeH = (std::max)(1, popupH);
    const int areaW = (std::max)(1, static_cast<int>(workArea.right - workArea.left));
    const int areaH = (std::max)(1, static_cast<int>(workArea.bottom - workArea.top));
    const int clampedW = (std::min)(safeW, areaW);
    const int clampedH = (std::min)(safeH, areaH);

    int left = anchorPt.x + kCursorOffsetDip;
    int top = anchorPt.y + kCursorOffsetDip;

    if (left + clampedW + kWorkAreaMarginDip > workArea.right) {
        left = anchorPt.x - clampedW - kCursorOffsetDip;
    }
    if (top + clampedH + kWorkAreaMarginDip > workArea.bottom) {
        top = anchorPt.y - clampedH - kCursorOffsetDip;
    }

    const int minLeft = workArea.left + kWorkAreaMarginDip;
    const int maxLeft = (std::max)(minLeft, static_cast<int>(workArea.right) - clampedW - kWorkAreaMarginDip);
    const int minTop = workArea.top + kWorkAreaMarginDip;
    const int maxTop = (std::max)(minTop, static_cast<int>(workArea.bottom) - clampedH - kWorkAreaMarginDip);

    left = std::clamp(left, minLeft, maxLeft);
    top = std::clamp(top, minTop, maxTop);
    return RECT{left, top, left + clampedW, top + clampedH};
}

std::string QuickTranslatePopupWindow::formatProviderDisplayLabel(
    const tools3000::core::translate::TranslationSettings& settings,
    std::string_view providerUsed) {
    if (!providerUsed.empty()) {
        if (providerUsed == "edge_free" || providerUsed == "edge") return "Edge Translate";
        if (providerUsed == "google_free" || providerUsed == "google") return "Google Translate";
        if (providerUsed == "deepl") return "DeepL";
        if (providerUsed == "claude" || providerUsed == "claude_cache") {
            return settings.claudeModel.empty() ? "Claude" : settings.claudeModel;
        }
        if (providerUsed == "index_translate") return "Index-Translate";
        if (providerUsed == "openai_compatible" || providerUsed == "openai_cache") {
            if (tools3000::core::translate::TranslationService::isKeylessPublicOpenAiUrl(settings.openaiBaseUrl)) {
                return "Index-Translate";
            }
            if (tools3000::core::translate::TranslationService::isLoopbackHttpUrl(settings.openaiBaseUrl)) {
                return settings.openaiModel.empty() ? "Ollama" : settings.openaiModel;
            }
            return settings.openaiModel.empty() ? "OpenAI API" : settings.openaiModel;
        }
    }
    const auto kind = tools3000::core::translate::TranslationService::parseProviderKind(settings.provider);
    if (kind == tools3000::core::translate::TranslationProviderKind::OpenAiCompatible) {
        if (tools3000::core::translate::TranslationService::isKeylessPublicOpenAiUrl(settings.openaiBaseUrl)) {
            return "Index-Translate";
        }
        return settings.openaiModel.empty() ? "OpenAI API" : settings.openaiModel;
    }
    if (kind == tools3000::core::translate::TranslationProviderKind::DeepL) {
        return "DeepL";
    }
    if (kind == tools3000::core::translate::TranslationProviderKind::Claude) {
        return settings.claudeModel.empty() ? "Claude" : settings.claudeModel;
    }
    if (kind == tools3000::core::translate::TranslationProviderKind::AutoFree) {
        if (settings.freePrimary == tools3000::core::translate::TranslationConstants::kFreePrimaryGoogle) {
            return "Google Translate";
        }
        return "Edge Translate";
    }
    return "Auto Translate";
}

std::string QuickTranslatePopupWindow::formatDirectionBadge(
    std::string_view detectedLang, std::string_view targetLang) {
    const std::string src = shortLangCode(detectedLang);
    const std::string dst = shortLangCode(targetLang);
    return src + " -> " + dst;
}

std::string QuickTranslatePopupWindow::formatLanguagePillLabel(
    std::string_view langCode,
    bool isChineseUi,
    bool isAutoTarget,
    std::string_view detectedLang) {
    if (QuickTranslateZhConvertHelper::isZhConvertTargetCode(langCode)) {
        return QuickTranslateZhConvertHelper::formatPillLabel(langCode, isChineseUi, isAutoTarget);
    }
    const std::string canon = tools3000::core::translate::TranslationService::canonicalizeLanguageCode(langCode);
    if (canon.empty() || canon == "auto") {
        if (!detectedLang.empty()) {
            if (const auto* det = findLangEntry(detectedLang)) {
                const std::wstring prefix = isChineseUi ? L"自动(" : L"Auto (";
                const std::wstring name = isChineseUi ? det->zhShort : det->enShort;
                return tools3000::core::WinUtils::wstringToUtf8(prefix + name + L")");
            }
        }
        return tools3000::core::WinUtils::wstringToUtf8(isChineseUi ? L"自动检测" : L"Auto");
    }
    if (const auto* entry = findLangEntry(canon)) {
        const std::wstring base = isChineseUi ? entry->zhShort : entry->enShort;
        if (isAutoTarget) {
            const std::wstring prefix = isChineseUi ? L"自动·" : L"Auto · ";
            return tools3000::core::WinUtils::wstringToUtf8(prefix + base);
        }
        return tools3000::core::WinUtils::wstringToUtf8(base);
    }
    return shortLangCode(canon);
}

QuickTranslatePopupWindow::LanguagePair QuickTranslatePopupWindow::computeSwappedLanguagePair(
    std::string_view currentSourcePref,
    std::string_view currentEffectiveTarget,
    std::string_view lastDistinctTarget,
    std::string_view settingsTargetLang,
    std::string_view settingsSecondaryLang,
    std::string_view uiLanguageCode) {
    using tools3000::core::translate::TranslationService;

    const std::string srcCanon = TranslationService::canonicalizeLanguageCode(currentSourcePref);
    std::string curTarget = TranslationService::canonicalizeLanguageCode(currentEffectiveTarget);
    if (curTarget.empty() || curTarget == "auto") {
        curTarget = "zh-CN";
    }

    // 情况 1：用户显式指定了源语种（如 日语 -> 简中），一键精准互换为 简中 -> 日语
    if (!srcCanon.empty() && srcCanon != "auto") {
        if (srcCanon == curTarget) {
            std::string fallback = TranslationService::canonicalizeLanguageCode(settingsSecondaryLang);
            if (fallback.empty() || fallback == "auto" || fallback == curTarget) {
                fallback = (curTarget == "en") ? "zh-CN" : "en";
            }
            return LanguagePair{"auto", fallback};
        }
        return LanguagePair{curTarget, srcCanon};
    }

    // 情况 2：自动检测源语种模式下，一键在最近使用的对偶目标语种或设置的主/副互译对之间切换
    const std::string lastTarget = TranslationService::canonicalizeLanguageCode(lastDistinctTarget);
    if (!lastTarget.empty() && lastTarget != "auto" && lastTarget != curTarget) {
        return LanguagePair{"auto", lastTarget};
    }

    std::string primary = TranslationService::canonicalizeLanguageCode(settingsTargetLang);
    if (primary.empty() || primary == "auto") {
        primary = TranslationService::canonicalizeLanguageCode(uiLanguageCode);
    }
    if (primary.empty() || primary == "auto") {
        primary = "zh-CN";
    }

    std::string secondary = TranslationService::canonicalizeLanguageCode(settingsSecondaryLang);
    if (secondary.empty() || secondary == "auto" || secondary == primary) {
        secondary = (primary == "en") ? "zh-CN" : "en";
    }

    const std::string nextTarget = (curTarget == primary) ? secondary : primary;
    return LanguagePair{"auto", nextTarget};
}

std::string QuickTranslatePopupWindow::nextQuickTargetLanguage(std::string_view currentOverride) noexcept {
    if (currentOverride.empty()) return "zh-CN";
    if (currentOverride == "zh-CN") return "en";
    if (currentOverride == "en") return "ja";
    return {};
}

void QuickTranslatePopupWindow::loadQuickLanguagePrefs(std::string& outSource, std::string& outTarget) const {
    outSource = "auto";
    outTarget = "auto";
    QuickTranslateZhConvertHelper::loadPersistedTargetPref(outTarget);
}

void QuickTranslatePopupWindow::saveQuickLanguagePrefs(
    std::string_view /*sourcePref*/, std::string_view targetPref) const {
    QuickTranslateZhConvertHelper::savePersistedTargetPref(targetPref);
}

bool QuickTranslatePopupWindow::initialize(HINSTANCE hInstance) {
    m_hInstance = hInstance ? hInstance : GetModuleHandleW(nullptr);
    m_shuttingDown.store(false, std::memory_order_release);

    // 自愈解锁历史上因浮窗内点击切换语种而被误写入锁死的持久化 quickSourceLang / quickTargetLang
    try {
        auto& cfg = tools3000::core::ConfigManager::instance();
        const std::string legacySrc = cfg.get<std::string>(kCfgQuickSourceLang, "auto");
        const std::string legacyDst = cfg.get<std::string>(kCfgQuickTargetLang, "auto");
        if (legacySrc != "auto" || legacyDst != "auto") {
            cfg.mergePatch({
                {"translate", {
                    {"quickSourceLang", "auto"},
                    {"quickTargetLang", "auto"}
                }}
            }, "/translate");
            LOG_INFO("QuickTranslatePopupWindow: cleared legacy persisted quick language lock (src={}, dst={})",
                     legacySrc, legacyDst);
        }
    } catch (...) {
    }

    WNDCLASSEXW wc{};
    wc.cbSize = sizeof(wc);
    wc.lpfnWndProc = windowProc;
    wc.hInstance = m_hInstance;
    wc.hCursor = LoadCursor(nullptr, IDC_ARROW);
    wc.lpszClassName = kPopupClassName;
    wc.style = CS_HREDRAW | CS_VREDRAW;
    RegisterClassExW(&wc);

    if (!m_d2dFactory) {
        D2D1CreateFactory(D2D1_FACTORY_TYPE_SINGLE_THREADED, m_d2dFactory.GetAddressOf());
    }
    if (!m_dwriteFactory) {
        DWriteCreateFactory(
            DWRITE_FACTORY_TYPE_SHARED,
            __uuidof(IDWriteFactory),
            reinterpret_cast<IUnknown**>(m_dwriteFactory.GetAddressOf()));
    }

    LOG_INFO("QuickTranslatePopupWindow initialized");
    return m_d2dFactory && m_dwriteFactory;
}

void QuickTranslatePopupWindow::shutdown() {
    hideProviderTip();
    m_shuttingDown.store(true, std::memory_order_release);
    tools3000::core::translate::TtsPlayer::instance().stop();
    {
        std::lock_guard lock(m_callbackMutex);
        m_openTranslatorCb = nullptr;
    }
    {
        std::lock_guard lock(m_workerMutex);
        cancelActiveWorkerLocked();
    }
    if (m_workerThread.joinable()) {
        tools3000::core::joinWorkerWhilePumpingSentMessages(m_workerThread, 1500);
    }

    discardDeviceResources();
    m_badgeFormat.Reset();
    m_sourceFormat.Reset();
    m_bodyFormat.Reset();
    m_btnFormat.Reset();
    m_bodyLayout.Reset();
    m_sourceEditHwnd = nullptr;
    m_dictLayout.Reset();

    if (HWND hwnd = m_hwnd.exchange(nullptr, std::memory_order_acq_rel)) {
        KillTimer(hwnd, kTimerLoadingAnim);
        KillTimer(hwnd, kTimerCopyReset);
        KillTimer(hwnd, kTimerDebounce);
        DestroyWindow(hwnd);
    }
    if (m_editFont) {
        DeleteObject(m_editFont);
        m_editFont = nullptr;
        m_editFontDpi = 0.0f;
    }
    if (m_editBgBrush) {
        DeleteObject(m_editBgBrush);
        m_editBgBrush = nullptr;
        m_editBgColorValid = false;
    }
    if (m_helperOwnerHwnd) {
        DestroyWindow(m_helperOwnerHwnd);
        m_helperOwnerHwnd = nullptr;
    }
    m_dwriteFactory.Reset();
    m_d2dFactory.Reset();
    m_state.store(PopupState::Hidden, std::memory_order_release);
}

void QuickTranslatePopupWindow::cancelActiveWorkerLocked() {
    if (m_activeCancelFlag) {
        m_activeCancelFlag->store(true, std::memory_order_release);
        m_activeCancelFlag.reset();
    }
}

void QuickTranslatePopupWindow::triggerQuickTranslate(
    POINT cursorPt, HWND foregroundHwnd, const std::string& hotkeyDisplay) {
    if (m_shuttingDown.load(std::memory_order_acquire)) {
        return;
    }

    // Re-focusing the current editor must not cancel its translation.
    const HWND popup = m_hwnd.load(std::memory_order_acquire);
    if (popup && foregroundHwnd == popup && IsWindowVisible(popup)) {
        tools3000::core::MainThreadDispatcher::instance().post([this]() {
            if (isVisible()) focusSourceEdit();
        });
        return;
    }

    const uint64_t reqId = m_requestSeq.fetch_add(1, std::memory_order_acq_rel) + 1;
    auto cancelFlag = std::make_shared<std::atomic<bool>>(false);
    const std::string traceId = tools3000::core::TraceId::current();

    LOG_INFO("Global selection/clipboard translate triggered: reqId={}, hotkey={}", reqId, hotkeyDisplay);

    std::jthread prevWorker;
    {
        std::lock_guard lock(m_workerMutex);
        cancelActiveWorkerLocked();
        m_activeCancelFlag = cancelFlag;
        prevWorker = std::move(m_workerThread);
        m_workerThread = std::jthread([this, reqId, cursorPt, foregroundHwnd, hotkeyDisplay, cancelFlag, traceId]() {
            tools3000::core::TraceId::setCurrent(traceId);
            if (cancelFlag->load(std::memory_order_acquire)) {
                return;
            }

            // 1. 优先尝试抓取前台窗口当前选区（仅当非自身浮窗时发 Ctrl+C）
            bool fromClipboard = false;
            std::string rawText;
            const HWND selfHwnd = m_hwnd.load(std::memory_order_acquire);
            if (foregroundHwnd != selfHwnd) {
                rawText = tools3000::core::WinUtils::captureSelectedText();
            }
            if (cancelFlag->load(std::memory_order_acquire)) {
                return;
            }

            std::string cleaned = sanitizeAndTrimInput(rawText);
            // 2. 未捕获到新选区变化时无缝回退读取剪贴板纯文本
            if (cleaned.empty()) {
                const std::string clipText = tools3000::core::WinUtils::getClipboardText();
                cleaned = sanitizeAndTrimInput(clipText);
                if (!cleaned.empty()) {
                    fromClipboard = true;
                }
            }

            if (cancelFlag->load(std::memory_order_acquire)) {
                return;
            }

            // 3. 未捕获到任何文本时不再 toast 拦截，而是打开空白翻译框并聚焦输入区
            if (cleaned.empty()) {
                LOG_INFO("Global translate opened empty editor: reqId={}", reqId);
                tools3000::core::MainThreadDispatcher::instance().post(
                    [this, reqId, cursorPt]() {
                        presentEmptyOnUiThread(reqId, cursorPt);
                    });
                return;
            }

            auto& svc = tools3000::core::translate::TranslationService::instance();
            const auto settings = svc.loadSettings();
            std::string sourcePref = "auto";
            std::string targetPref = "auto";
            loadQuickLanguagePrefs(sourcePref, targetPref);

            if (QuickTranslateZhConvertHelper::isZhConvertTargetCode(targetPref)) {
                dispatchZhConvertResultOnUiThread(reqId, cleaned, fromClipboard, targetPref, cursorPt, foregroundHwnd);
                return;
            }

            const bool lockTarget = (targetPref != "auto");
            const std::string uiLangTag = tools3000::core::UiI18n::getEffectiveLanguageTag();
            const std::string effectiveTarget = lockTarget
                ? targetPref
                : tools3000::core::translate::TranslationService::resolveEffectiveTargetLanguage(
                      {cleaned},
                      settings.targetLang,
                      settings.secondaryTargetLang,
                      uiLangTag);
            const std::string providerLabel = formatProviderDisplayLabel(settings);

            LOG_INFO("Global translate executing: reqId={}, source={}, chars={}, srcLang={}, previewTarget={}, locked={}, provider={}",
                     reqId, fromClipboard ? "clipboard" : "selection", cleaned.size(),
                     sourcePref, effectiveTarget, lockTarget, settings.provider);

            // 3. 1ms 内立即在 UI 线程弹出加载中轻量卡片
            tools3000::core::MainThreadDispatcher::instance().post(
                [this, reqId, cleaned, fromClipboard, providerLabel, sourcePref, targetPref, effectiveTarget, cursorPt, foregroundHwnd]() {
                    m_sourceHwnd = foregroundHwnd;
                    presentLoadingOnUiThread(
                        reqId, cleaned, fromClipboard, providerLabel,
                        sourcePref, targetPref, effectiveTarget, cursorPt, false);
                });

            // 3b. 若原文为单个英文词，后台并发查询词典（绝不阻塞主翻译链路）
            if (tools3000::core::translate::TranslateDictionary::isLookupEligibleWord(cleaned)) {
                startAsyncWordLookup(reqId, cleaned, cancelFlag);
            }

            // 4. 异步调用统一 TranslationService 单一事实源：
            //    自动模式下严禁把 previewTarget 回填进 targetLangOverride，避免二次 resolveEffectiveTargetLanguage 导致方向翻转
            tools3000::core::translate::TranslationBatchRequest req;
            req.texts = {cleaned};
            req.sourceLangOverride = sourcePref;
            req.targetLangOverride = lockTarget ? targetPref : std::string{};
            req.lockTargetLanguage = lockTarget;
            req.uiLanguageCode = uiLangTag;
            req.onStage = [this, reqId, settings](
                              tools3000::core::translate::TranslationStage stage,
                              uint32_t current,
                              uint32_t total,
                              const std::string& detail) {
                const bool zhUi = tools3000::core::isUiLanguageChinese();
                const std::string provName =
                    tools3000::core::translate::TranslationService::formatProviderShortName(detail, zhUi);
                std::string msgUtf8;
                std::string nextProvLabel;
                if (stage == tools3000::core::translate::TranslationStage::SwitchingFallback) {
                    msgUtf8 = zhUi
                        ? ("主通道响应较慢，已自动切换至 " + provName + "...")
                        : ("Primary route slow, switching to " + provName + "...");
                    nextProvLabel = formatProviderDisplayLabel(settings, detail);
                } else if (stage == tools3000::core::translate::TranslationStage::RetryingTransient) {
                    msgUtf8 = zhUi
                        ? ("网络波动，正在自动重试 (" + provName + ")...")
                        : ("Route busy, retrying (" + provName + ")...");
                } else if (stage == tools3000::core::translate::TranslationStage::BatchProgress && total > 1) {
                    const uint32_t idx = (std::min)(current + 1u, total);
                    msgUtf8 = zhUi
                        ? ("长文本分批翻译中（第 " + std::to_string(idx) + "/" + std::to_string(total) + " 批）...")
                        : ("Translating batch " + std::to_string(idx) + "/" + std::to_string(total) + "...");
                } else {
                    return;
                }
                tools3000::core::MainThreadDispatcher::instance().post(
                    [this, reqId, msgUtf8 = std::move(msgUtf8), nextProvLabel = std::move(nextProvLabel)]() {
                        updateLoadingStageOnUiThread(reqId, msgUtf8, nextProvLabel);
                    });
            };
            const auto res = svc.translateBatch(req, cancelFlag.get());

            if (cancelFlag->load(std::memory_order_acquire) ||
                m_shuttingDown.load(std::memory_order_acquire)) {
                return;
            }

            if (res.success && !res.translations.empty() && !res.translations[0].empty()) {
                const bool zhUi = tools3000::core::isUiLanguageChinese();
                std::string finalProvider;
                std::string finalDetail;
                tools3000::core::translate::TranslationService::formatProviderSummary(
                    settings, res, zhUi, finalProvider, finalDetail);
                if (finalProvider.empty()) {
                    finalProvider = formatProviderDisplayLabel(settings, res.providerUsed);
                }
                const std::string finalTarget = res.effectiveTargetLang.empty() ? effectiveTarget : res.effectiveTargetLang;
                const std::string finalDetected = res.detectedSourceLang;
                const std::string translated = res.translations[0];
                tools3000::core::translate::TranslateVault::instance().addHistory(
                    cleaned, translated, finalDetected, finalTarget, res.providerUsed, settings.promptPreset);
                LOG_INFO("Global translate completed: reqId={}, providerUsed={}, outChars={}",
                         reqId, res.providerUsed, translated.size());
                tools3000::core::MainThreadDispatcher::instance().post(
                    [this, reqId, translated, finalDetected, finalTarget, finalProvider, finalDetail]() {
                        presentResultOnUiThread(reqId, translated, finalDetected, finalTarget, finalProvider, finalDetail);
                    });
            } else {
                const std::string errMsg = formatUserFacingError(res);
                LOG_WARN("Global translate failed: reqId={}, code={}, detail={}",
                         reqId, res.errorCode, res.errorDetail);
                tools3000::core::MainThreadDispatcher::instance().post(
                    [this, reqId, errMsg, providerLabel]() {
                        presentErrorOnUiThread(reqId, errMsg, providerLabel);
                    });
            }
        });
    }
    if (prevWorker.joinable()) {
        prevWorker.detach();
    }
}

void QuickTranslatePopupWindow::translateTextAsync(
    const std::string& textUtf8,
    bool fromClipboard,
    POINT anchorPt,
    bool bypassCache,
    const std::string& targetLangOverride,
    const std::string& sourceLangOverride,
    bool preserveManualEdit) {
    if (m_shuttingDown.load(std::memory_order_acquire)) {
        return;
    }
    const std::string cleaned = sanitizeAndTrimInput(textUtf8);
    if (cleaned.empty()) {
        presentEmptyOnUiThread(m_requestSeq.fetch_add(1, std::memory_order_acq_rel) + 1, anchorPt);
        return;
    }

    const uint64_t reqId = m_requestSeq.fetch_add(1, std::memory_order_acq_rel) + 1;
    if (QuickTranslateZhConvertHelper::isZhConvertTargetCode(targetLangOverride)) {
        dispatchZhConvertResultOnUiThread(reqId, cleaned, fromClipboard, targetLangOverride, anchorPt, m_sourceHwnd, preserveManualEdit);
        return;
    }
    auto cancelFlag = std::make_shared<std::atomic<bool>>(false);
    const std::string traceId = tools3000::core::TraceId::current();

    auto& svc = tools3000::core::translate::TranslationService::instance();
    const auto settings = svc.loadSettings();

    const std::string canonSrc = tools3000::core::translate::TranslationService::canonicalizeLanguageCode(sourceLangOverride);
    const std::string sourcePref = (canonSrc.empty() || canonSrc == "auto") ? "auto" : canonSrc;
    const std::string canonDst = tools3000::core::translate::TranslationService::canonicalizeLanguageCode(targetLangOverride);
    const std::string targetPref = (canonDst.empty() || canonDst == "auto") ? "auto" : canonDst;
    const bool lockTarget = (targetPref != "auto");

    const std::string uiLangTag = tools3000::core::UiI18n::getEffectiveLanguageTag();
    const std::string effectiveTarget = lockTarget
        ? targetPref
        : tools3000::core::translate::TranslationService::resolveEffectiveTargetLanguage(
              {cleaned},
              settings.targetLang,
              settings.secondaryTargetLang,
              uiLangTag);
    const std::string providerLabel = formatProviderDisplayLabel(settings);

    tools3000::core::MainThreadDispatcher::instance().post(
        [this, reqId, cleaned, fromClipboard, providerLabel, sourcePref, targetPref, effectiveTarget, anchorPt, preserveManualEdit]() {
            presentLoadingOnUiThread(
                reqId, cleaned, fromClipboard, providerLabel,
                sourcePref, targetPref, effectiveTarget, anchorPt, preserveManualEdit);
        });

    if (tools3000::core::translate::TranslateDictionary::isLookupEligibleWord(cleaned)) {
        startAsyncWordLookup(reqId, cleaned, cancelFlag);
    }

    std::jthread prevWorker;
    {
        std::lock_guard lock(m_workerMutex);
        cancelActiveWorkerLocked();
        m_activeCancelFlag = cancelFlag;
        prevWorker = std::move(m_workerThread);
        m_workerThread = std::jthread([this, reqId, cleaned, sourcePref, targetPref, effectiveTarget, lockTarget, uiLangTag, settings, providerLabel, bypassCache, cancelFlag, traceId]() {
            tools3000::core::TraceId::setCurrent(traceId);
            if (cancelFlag->load(std::memory_order_acquire)) return;

            tools3000::core::translate::TranslationBatchRequest req;
            req.texts = {cleaned};
            req.sourceLangOverride = sourcePref;
            req.targetLangOverride = lockTarget ? targetPref : std::string{};
            req.lockTargetLanguage = lockTarget;
            req.uiLanguageCode = uiLangTag;
            req.bypassCache = bypassCache;
            req.onStage = [this, reqId, settings](
                              tools3000::core::translate::TranslationStage stage,
                              uint32_t current,
                              uint32_t total,
                              const std::string& detail) {
                const bool zhUi = tools3000::core::isUiLanguageChinese();
                const std::string provName =
                    tools3000::core::translate::TranslationService::formatProviderShortName(detail, zhUi);
                std::string msgUtf8;
                std::string nextProvLabel;
                if (stage == tools3000::core::translate::TranslationStage::SwitchingFallback) {
                    msgUtf8 = zhUi
                        ? ("主通道响应较慢，已自动切换至 " + provName + "...")
                        : ("Primary route slow, switching to " + provName + "...");
                    nextProvLabel = formatProviderDisplayLabel(settings, detail);
                } else if (stage == tools3000::core::translate::TranslationStage::RetryingTransient) {
                    msgUtf8 = zhUi
                        ? ("网络波动，正在自动重试 (" + provName + ")...")
                        : ("Route busy, retrying (" + provName + ")...");
                } else if (stage == tools3000::core::translate::TranslationStage::BatchProgress && total > 1) {
                    const uint32_t idx = (std::min)(current + 1u, total);
                    msgUtf8 = zhUi
                        ? ("长文本分批翻译中（第 " + std::to_string(idx) + "/" + std::to_string(total) + " 批）...")
                        : ("Translating batch " + std::to_string(idx) + "/" + std::to_string(total) + "...");
                } else {
                    return;
                }
                tools3000::core::MainThreadDispatcher::instance().post(
                    [this, reqId, msgUtf8 = std::move(msgUtf8), nextProvLabel = std::move(nextProvLabel)]() {
                        updateLoadingStageOnUiThread(reqId, msgUtf8, nextProvLabel);
                    });
            };
            const auto res = tools3000::core::translate::TranslationService::instance().translateBatch(
                req, cancelFlag.get());

            if (cancelFlag->load(std::memory_order_acquire) ||
                m_shuttingDown.load(std::memory_order_acquire)) {
                return;
            }
            if (res.success && !res.translations.empty() && !res.translations[0].empty()) {
                const bool zhUi = tools3000::core::isUiLanguageChinese();
                std::string finalProvider;
                std::string finalDetail;
                tools3000::core::translate::TranslationService::formatProviderSummary(
                    settings, res, zhUi, finalProvider, finalDetail);
                if (finalProvider.empty()) {
                    finalProvider = formatProviderDisplayLabel(settings, res.providerUsed);
                }
                const std::string finalTarget = res.effectiveTargetLang.empty() ? effectiveTarget : res.effectiveTargetLang;
                const std::string finalDetected = res.detectedSourceLang;
                const std::string translated = res.translations[0];
                tools3000::core::translate::TranslateVault::instance().addHistory(
                    cleaned, translated, finalDetected, finalTarget, res.providerUsed, settings.promptPreset);
                tools3000::core::MainThreadDispatcher::instance().post(
                    [this, reqId, translated, finalDetected, finalTarget, finalProvider, finalDetail]() {
                        presentResultOnUiThread(reqId, translated, finalDetected, finalTarget, finalProvider, finalDetail);
                    });
            } else {
                const std::string errMsg = formatUserFacingError(res);
                tools3000::core::MainThreadDispatcher::instance().post(
                    [this, reqId, errMsg, providerLabel]() {
                        presentErrorOnUiThread(reqId, errMsg, providerLabel);
                    });
            }
        });
    }
    if (prevWorker.joinable()) {
        prevWorker.detach();
    }
}

void QuickTranslatePopupWindow::ensureWindowCreated() {
    if (HWND existing = m_hwnd.load(std::memory_order_acquire); existing && IsWindow(existing)) {
        return;
    }
    if (!m_hInstance) {
        m_hInstance = GetModuleHandleW(nullptr);
    }
    if (!m_d2dFactory || !m_dwriteFactory) {
        initialize(m_hInstance);
    }
    if (!m_helperOwnerHwnd || !IsWindow(m_helperOwnerHwnd)) {
        m_helperOwnerHwnd = tools3000::core::WinUtils::createOverlayHelperOwner(
            m_hInstance, L"Tools3000_QuickTranslateHelperOwner");
    }

    HWND hwnd = CreateWindowExW(
        WS_EX_TOPMOST | WS_EX_TOOLWINDOW,
        kPopupClassName,
        L"Tools3000 Quick Translate",
        WS_POPUP | WS_CLIPCHILDREN | WS_CLIPSIBLINGS,
        0, 0, 468, 220,
        m_helperOwnerHwnd,
        nullptr,
        m_hInstance,
        this);
    if (!hwnd) {
        LOG_ERROR("Failed to create QuickTranslatePopupWindow: error={}", GetLastError());
        return;
    }
    SetWindowLongPtrW(hwnd, GWLP_USERDATA, reinterpret_cast<LONG_PTR>(this));
    // 严禁调用带 WS_EX_LAYERED | WS_EX_TRANSPARENT | WS_EX_NOACTIVATE 的 applyTaskbarSafeOverlayStyle：
    // 本浮窗是可交互 ID2D1HwndRenderTarget 弹窗，叠加 WS_EX_LAYERED 会导致客户区全透明成空框且鼠标点击穿透。
    SetPropW(hwnd, L"NonRudeHWND", reinterpret_cast<HANDLE>(TRUE));
    tools3000::core::WinUtils::allowWindowCapture(hwnd);
    m_dpiScale = std::clamp(
        tools3000::core::WinUtils::getUiScale(hwnd),
        tools3000::core::dpi::MinUserUiScale,
        tools3000::core::dpi::MaxEffectiveUiScale);
    createSourceEdit(hwnd);
    m_hwnd.store(hwnd, std::memory_order_release);
}

void QuickTranslatePopupWindow::createSourceEdit(HWND parent) {
    if (!parent || !IsWindow(parent)) return;
    if (m_sourceEditHwnd && IsWindow(m_sourceEditHwnd)) return;

    HWND edit = CreateWindowExW(
        0,
        L"EDIT",
        L"",
        WS_CHILD | WS_VISIBLE | ES_LEFT | ES_MULTILINE | ES_AUTOVSCROLL | ES_WANTRETURN,
        0, 0, 100, 24,
        parent,
        reinterpret_cast<HMENU>(static_cast<UINT_PTR>(kControlIdSourceEdit)),
        m_hInstance ? m_hInstance : GetModuleHandleW(nullptr),
        nullptr);
    if (!edit) {
        LOG_WARN("QuickTranslatePopupWindow: failed to create source EDIT control");
        return;
    }
    SetWindowLongPtrW(edit, GWLP_USERDATA, reinterpret_cast<LONG_PTR>(this));
    SetWindowSubclass(edit, editSubclassProc, kEditSubclassId, reinterpret_cast<DWORD_PTR>(this));
    SendMessageW(edit, EM_SETLIMITTEXT, static_cast<WPARAM>(2000), 0);
    SendMessageW(edit, EM_SETMARGINS, EC_LEFTMARGIN | EC_RIGHTMARGIN, MAKELPARAM(0, 0));
    m_sourceEditHwnd = edit;
    ensureSourceEditStyling();
}

void QuickTranslatePopupWindow::ensureSourceEditStyling() {
    if (!m_sourceEditHwnd || !IsWindow(m_sourceEditHwnd)) return;

    const auto palette = PopupPalette::current();
    auto toColorRef = [](const D2D1_COLOR_F& c) -> COLORREF {
        const BYTE r = static_cast<BYTE>(std::clamp(c.r, 0.0f, 1.0f) * 255.0f + 0.5f);
        const BYTE g = static_cast<BYTE>(std::clamp(c.g, 0.0f, 1.0f) * 255.0f + 0.5f);
        const BYTE b = static_cast<BYTE>(std::clamp(c.b, 0.0f, 1.0f) * 255.0f + 0.5f);
        return RGB(r, g, b);
    };
    const COLORREF bg = toColorRef(palette.sourceBoxBg);
    const COLORREF fg = toColorRef(palette.sourceText);
    const COLORREF muted = toColorRef(palette.mutedText);
    if (!m_editBgBrush || !m_editBgColorValid || m_editBgColor != bg) {
        if (m_editBgBrush) DeleteObject(m_editBgBrush);
        m_editBgBrush = CreateSolidBrush(bg);
        m_editBgColor = bg;
        m_editBgColorValid = true;
    }
    m_editTextColor = fg;
    m_editMutedColor = muted;

    const float dpi = (std::max)(0.5f, m_dpiScale);
    if (!m_editFont || std::abs(m_editFontDpi - dpi) > 0.001f) {
        const wchar_t* face = m_dwriteFactory
            ? tools3000::core::resolveInstalledUiFontFamily(m_dwriteFactory.Get())
            : L"Microsoft YaHei UI";
        const int heightPx = -static_cast<int>(std::lround(12.5f * dpi));
        HFONT newFont = CreateFontW(
            heightPx, 0, 0, 0, FW_MEDIUM, FALSE, FALSE, FALSE,
            DEFAULT_CHARSET, OUT_DEFAULT_PRECIS, CLIP_DEFAULT_PRECIS,
            CLEARTYPE_QUALITY, DEFAULT_PITCH | FF_SWISS, face);
        if (newFont) {
            HFONT oldFont = m_editFont;
            m_editFont = newFont;
            SendMessageW(m_sourceEditHwnd, WM_SETFONT, reinterpret_cast<WPARAM>(m_editFont), TRUE);
            if (oldFont) DeleteObject(oldFont);
        }
        m_editFontDpi = dpi;
    }
    InvalidateRect(m_sourceEditHwnd, nullptr, TRUE);
}

void QuickTranslatePopupWindow::setSourceEditTextProgrammatically(
    const std::string& textUtf8, bool caretAtEnd) {
    if (!m_sourceEditHwnd || !IsWindow(m_sourceEditHwnd)) return;
    const std::wstring wide = tools3000::core::WinUtils::utf8ToWstring(textUtf8);
    // 统一换行为 CRLF，符合 EDIT 控件的多行文本约定
    std::wstring normalized;
    normalized.reserve(wide.size() + 8);
    for (wchar_t ch : wide) {
        if (ch == L'\r') continue;
        if (ch == L'\n') normalized.append(L"\r\n");
        else normalized.push_back(ch);
    }
    m_programmaticEditUpdate = true;
    SetWindowTextW(m_sourceEditHwnd, normalized.c_str());
    if (caretAtEnd) {
        const int len = GetWindowTextLengthW(m_sourceEditHwnd);
        SendMessageW(m_sourceEditHwnd, EM_SETSEL, len, len);
        SendMessageW(m_sourceEditHwnd, EM_SCROLLCARET, 0, 0);
    }
    m_programmaticEditUpdate = false;
}

std::wstring QuickTranslatePopupWindow::readSourceEditWide() const {
    if (!m_sourceEditHwnd || !IsWindow(m_sourceEditHwnd)) return {};
    const int len = GetWindowTextLengthW(m_sourceEditHwnd);
    if (len <= 0) return {};
    std::wstring buf(static_cast<size_t>(len) + 1, L'\0');
    const int copied = GetWindowTextW(m_sourceEditHwnd, buf.data(), len + 1);
    if (copied <= 0) return {};
    buf.resize(static_cast<size_t>(copied));
    return buf;
}

std::string QuickTranslatePopupWindow::readSourceEditUtf8() const {
    const std::wstring wide = readSourceEditWide();
    if (wide.empty()) return {};
    // 去掉 CONTROL 字符前的纯 CRLF 归一交给 sanitizeAndTrimInput
    return tools3000::core::WinUtils::wstringToUtf8(wide);
}

bool QuickTranslatePopupWindow::hasRawSourceInput() const {
    if (!m_sourceEditHwnd || !IsWindow(m_sourceEditHwnd)) return !m_sourceTextUtf8.empty();
    return GetWindowTextLengthW(m_sourceEditHwnd) > 0;
}

void QuickTranslatePopupWindow::invalidateInFlightOnUiThread() {
    hideProviderTip();
    m_providerDetailUtf8.clear();
    // 使所有更早的异步结果失效，并取消后台翻译请求
    m_activeUiRequestId = m_requestSeq.fetch_add(1, std::memory_order_acq_rel) + 1;
    {
        std::lock_guard lock(m_workerMutex);
        cancelActiveWorkerLocked();
    }
    if (HWND hwnd = m_hwnd.load(std::memory_order_acquire); hwnd && IsWindow(hwnd)) {
        KillTimer(hwnd, kTimerLoadingAnim);
    }
}

void QuickTranslatePopupWindow::focusSourceEdit() {
    if (!m_sourceEditHwnd || !IsWindow(m_sourceEditHwnd)) return;
    if (HWND hwnd = m_hwnd.load(std::memory_order_acquire); hwnd && IsWindow(hwnd)) {
        SetForegroundWindow(hwnd);
    }
    SetFocus(m_sourceEditHwnd);
}

void QuickTranslatePopupWindow::handleSourceEditChanged() {
    if (m_programmaticEditUpdate) return;
    if (m_editImeComposing) return;
    const std::string rawUtf8 = readSourceEditUtf8();
    const std::string cleaned = sanitizeAndTrimInput(rawUtf8);
    if (cleaned.empty()) {
        cancelDebounceTranslation();
        if (m_state.load(std::memory_order_acquire) == PopupState::Empty && m_sourceTextUtf8.empty()) {
            rebuildLayoutsAndResize(false);
            render();
            return;
        }
        invalidateInFlightOnUiThread();
        m_sourceTextUtf8.clear();
    m_dictPhoneticUtf8.clear();
    m_dictSummaryUtf8.clear();
    m_dictLayout.Reset();
    m_isSavedInVocab = false;
        m_translatedTextUtf8.clear();
        m_errorTextUtf8.clear();
        m_loadingStageTextUtf8.clear();
        m_detectedSourceLang.clear();
        m_scrollY = 0.0f;
        m_state.store(PopupState::Empty, std::memory_order_release);
        rebuildLayoutsAndResize(false);
        render();
        return;
    }
    if (cleaned == m_sourceTextUtf8) {
        // Trailing whitespace can change the control height without changing the request.
        rebuildLayoutsAndResize(false);
        render();
        if (state() == PopupState::Pending) scheduleDebounceTranslation();
        return;
    }
    // 文本已变：立即让旧的翻译请求与结果失效，避免旧结果覆盖当前输入
    invalidateInFlightOnUiThread();
    m_manualInput = true;
    m_dictPhoneticUtf8.clear();
    m_dictSummaryUtf8.clear();
    m_dictLayout.Reset();
    m_isSavedInVocab = false;
    m_fromClipboard = false;
    m_sourceTextUtf8 = cleaned;
    // 文本已变，旧译文不再可信
    m_translatedTextUtf8.clear();
    m_errorTextUtf8.clear();
    m_loadingStageTextUtf8.clear();
    m_copiedFeedbackActive = false;
    m_state.store(PopupState::Pending, std::memory_order_release);
    rebuildLayoutsAndResize(false);
    render();
    scheduleDebounceTranslation();
}

void QuickTranslatePopupWindow::scheduleDebounceTranslation() {
    HWND hwnd = m_hwnd.load(std::memory_order_acquire);
    if (!hwnd || !IsWindow(hwnd)) return;
    m_debounceDue = GetTickCount64() + kDebounceMs;
    SetTimer(hwnd, kTimerDebounce, kDebounceMs, nullptr);
}

void QuickTranslatePopupWindow::cancelDebounceTranslation() {
    m_debounceDue = 0;
    if (HWND hwnd = m_hwnd.load(std::memory_order_acquire)) {
        KillTimer(hwnd, kTimerDebounce);
    }
}

void QuickTranslatePopupWindow::translateSourceEditNow(bool bypassCache) {
    HWND hwnd = m_hwnd.load(std::memory_order_acquire);
    if (m_editImeComposing) return;
    cancelDebounceTranslation();
    if (!m_sourceEditHwnd || !IsWindow(m_sourceEditHwnd)) return;
    const std::string editedRaw = readSourceEditUtf8();
    const std::string cleaned = sanitizeAndTrimInput(editedRaw);
    if (cleaned.empty()) {
        invalidateInFlightOnUiThread();
        m_sourceTextUtf8.clear();
    m_dictPhoneticUtf8.clear();
    m_dictSummaryUtf8.clear();
    m_dictLayout.Reset();
    m_isSavedInVocab = false;
        m_translatedTextUtf8.clear();
        m_errorTextUtf8.clear();
        m_loadingStageTextUtf8.clear();
        m_detectedSourceLang.clear();
        m_scrollY = 0.0f;
        m_state.store(PopupState::Empty, std::memory_order_release);
        rebuildLayoutsAndResize(false);
        render();
        return;
    }

    // Share the upstream dictionary, OpenCC and cancellation path without resetting the editor.
    translateTextAsync(cleaned, false, m_anchorPt, bypassCache, m_targetLangPref, m_sourceLangPref,
                       /*preserveManualEdit=*/true);
}

void QuickTranslatePopupWindow::clearSourceAndTranslation() {
    HWND hwnd = m_hwnd.load(std::memory_order_acquire);
    if (hwnd && IsWindow(hwnd)) {
        cancelDebounceTranslation();
        KillTimer(hwnd, kTimerLoadingAnim);
    }
    invalidateInFlightOnUiThread();
    m_sourceTextUtf8.clear();
    m_dictPhoneticUtf8.clear();
    m_dictSummaryUtf8.clear();
    m_dictLayout.Reset();
    m_isSavedInVocab = false;
    m_translatedTextUtf8.clear();
    m_errorTextUtf8.clear();
    m_loadingStageTextUtf8.clear();
    m_detectedSourceLang.clear();
    m_copiedFeedbackActive = false;
    m_manualInput = false;
    m_fromClipboard = false;
    m_scrollY = 0.0f;
    setSourceEditTextProgrammatically({}, false);
    m_state.store(PopupState::Empty, std::memory_order_release);
    rebuildLayoutsAndResize(false);
    render();
    focusSourceEdit();
}

LRESULT CALLBACK QuickTranslatePopupWindow::editSubclassProc(
    HWND hwnd, UINT msg, WPARAM wParam, LPARAM lParam, UINT_PTR idSubclass, DWORD_PTR refData) {
    auto* self = reinterpret_cast<QuickTranslatePopupWindow*>(refData);
    if (!self || idSubclass != kEditSubclassId) {
        return DefSubclassProc(hwnd, msg, wParam, lParam);
    }
    switch (msg) {
        case WM_PAINT: {
            // 多行 EDIT 不支持 EM_SETCUEBANNER，这里在空文本时自绘占位提示
            const LRESULT paintResult = DefSubclassProc(hwnd, msg, wParam, lParam);
            if (GetWindowTextLengthW(hwnd) == 0 && !self->m_editImeComposing) {
                HDC hdc = GetDC(hwnd);
                if (hdc) {
                    RECT rc{};
                    GetClientRect(hwnd, &rc);
                    const std::wstring placeholder =
                        tools3000::core::trW(L"请输入要翻译的内容", L"Enter text to translate");
                    const int savedBkMode = SetBkMode(hdc, TRANSPARENT);
                    const COLORREF savedColor = SetTextColor(hdc, self->m_editMutedColor);
                    HGDIOBJ oldFont = self->m_editFont ? SelectObject(hdc, self->m_editFont) : nullptr;
                    RECT textRc = rc;
                    textRc.left += 2;
                    DrawTextW(hdc, placeholder.c_str(), static_cast<int>(placeholder.size()), &textRc,
                              DT_LEFT | DT_TOP | DT_SINGLELINE | DT_NOPREFIX);
                    if (oldFont) SelectObject(hdc, oldFont);
                    SetTextColor(hdc, savedColor);
                    SetBkMode(hdc, savedBkMode);
                    ReleaseDC(hwnd, hdc);
                }
            }
            return paintResult;
        }
        case WM_SETFOCUS: {
            InvalidateRect(hwnd, nullptr, FALSE);
            break;
        }
        case WM_KILLFOCUS: {
            InvalidateRect(hwnd, nullptr, FALSE);
            break;
        }
        case WM_KEYDOWN: {
            if (self->m_editImeComposing) break;
            if (wParam == VK_ESCAPE) {
                self->hide();
                return 0;
            }
            if (wParam == VK_RETURN) {
                const bool shift = (GetKeyState(VK_SHIFT) & 0x8000) != 0;
                if (shift) {
                    // Shift+Enter：执行 EDIT 默认的换行插入
                    return DefSubclassProc(hwnd, msg, wParam, lParam);
                }
                self->m_swallowReturnChar = true;
                self->translateSourceEditNow(/*bypassCache=*/true);
                return 0;
            }
            if (wParam == 'A' && ((GetKeyState(VK_CONTROL) & 0x8000) != 0)) {
                SendMessageW(hwnd, EM_SETSEL, 0, -1);
                return 0;
            }
            if (wParam == 'C' && ((GetKeyState(VK_CONTROL) & 0x8000) != 0)) {
                DWORD selStart = 0, selEnd = 0;
                SendMessageW(hwnd, EM_GETSEL, reinterpret_cast<WPARAM>(&selStart), reinterpret_cast<LPARAM>(&selEnd));
                if (selStart == selEnd) {
                    self->copyTranslationToClipboard();
                    return 0;
                }
                return DefSubclassProc(hwnd, msg, wParam, lParam);
            }
            break;
        }
        case WM_KEYUP: {
            if (wParam == VK_RETURN) {
                self->m_swallowReturnChar = false;
            }
            break;
        }
        case WM_MOUSEWHEEL: {
            const short delta = GET_WHEEL_DELTA_WPARAM(wParam);
            const int lines = -static_cast<int>(delta / WHEEL_DELTA) * 3;
            if (lines != 0) {
                SendMessageW(hwnd, EM_LINESCROLL, 0, lines);
                return 0;
            }
            break;
        }
        case WM_CHAR: {
            if (wParam == '\r' && self->m_swallowReturnChar) {
                self->m_swallowReturnChar = false;
                return 0;
            }
            break;
        }
        case WM_IME_STARTCOMPOSITION: {
            self->cancelDebounceTranslation();
            self->m_editImeComposing = true;
            InvalidateRect(hwnd, nullptr, FALSE);
            return DefSubclassProc(hwnd, msg, wParam, lParam);
        }
        case WM_IME_ENDCOMPOSITION: {
            const LRESULT r = DefSubclassProc(hwnd, msg, wParam, lParam);
            self->m_editImeComposing = false;
            self->handleSourceEditChanged();
            InvalidateRect(hwnd, nullptr, FALSE);
            return r;
        }
        case WM_NCDESTROY: {
            RemoveWindowSubclass(hwnd, editSubclassProc, kEditSubclassId);
            break;
        }
        default:
            break;
    }
    return DefSubclassProc(hwnd, msg, wParam, lParam);
}

bool QuickTranslatePopupWindow::createDeviceResources() {
    HWND hwnd = m_hwnd.load(std::memory_order_acquire);
    if (!hwnd || !IsWindow(hwnd) || !m_d2dFactory) {
        return false;
    }
    if (m_renderTarget) {
        return true;
    }
    RECT rc{};
    GetClientRect(hwnd, &rc);
    const D2D1_SIZE_U size = D2D1::SizeU(
        static_cast<UINT32>((std::max)(1L, rc.right - rc.left)),
        static_cast<UINT32>((std::max)(1L, rc.bottom - rc.top)));
    auto rtProps = D2D1::RenderTargetProperties();
    rtProps.dpiX = 96.0f * m_dpiScale;
    rtProps.dpiY = 96.0f * m_dpiScale;
    const HRESULT hr = m_d2dFactory->CreateHwndRenderTarget(
        rtProps,
        D2D1::HwndRenderTargetProperties(hwnd, size, D2D1_PRESENT_OPTIONS_IMMEDIATELY),
        m_renderTarget.GetAddressOf());
    if (FAILED(hr) || !m_renderTarget) {
        return false;
    }
    m_renderTarget->SetTextAntialiasMode(D2D1_TEXT_ANTIALIAS_MODE_CLEARTYPE);
    return true;
}

void QuickTranslatePopupWindow::discardDeviceResources() {
    m_renderTarget.Reset();
}

void QuickTranslatePopupWindow::rebuildTextFormats() {
    if (!m_dwriteFactory) return;
    const wchar_t* fontFamily = tools3000::core::resolveInstalledUiFontFamily(m_dwriteFactory.Get());
    const wchar_t* localeName = tools3000::core::resolveInstalledUiLocaleNameW();

    m_badgeFormat.Reset();
    m_dwriteFactory->CreateTextFormat(
        fontFamily, nullptr, DWRITE_FONT_WEIGHT_SEMI_BOLD,
        DWRITE_FONT_STYLE_NORMAL, DWRITE_FONT_STRETCH_NORMAL,
        12.0f, localeName, m_badgeFormat.GetAddressOf());
    if (m_badgeFormat) {
        m_badgeFormat->SetParagraphAlignment(DWRITE_PARAGRAPH_ALIGNMENT_CENTER);
        m_badgeFormat->SetWordWrapping(DWRITE_WORD_WRAPPING_NO_WRAP);
    }

    m_sourceFormat.Reset();
    m_dwriteFactory->CreateTextFormat(
        fontFamily, nullptr, DWRITE_FONT_WEIGHT_MEDIUM,
        DWRITE_FONT_STYLE_NORMAL, DWRITE_FONT_STRETCH_NORMAL,
        12.5f, localeName, m_sourceFormat.GetAddressOf());
    if (m_sourceFormat) {
        m_sourceFormat->SetWordWrapping(DWRITE_WORD_WRAPPING_WRAP);
        DWRITE_TRIMMING trimming{};
        trimming.granularity = DWRITE_TRIMMING_GRANULARITY_CHARACTER;
        Microsoft::WRL::ComPtr<IDWriteInlineObject> ellipsis;
        if (SUCCEEDED(m_dwriteFactory->CreateEllipsisTrimmingSign(m_sourceFormat.Get(), ellipsis.GetAddressOf()))) {
            m_sourceFormat->SetTrimming(&trimming, ellipsis.Get());
        }
    }

    m_bodyFormat.Reset();
    m_dwriteFactory->CreateTextFormat(
        fontFamily, nullptr, DWRITE_FONT_WEIGHT_MEDIUM,
        DWRITE_FONT_STYLE_NORMAL, DWRITE_FONT_STRETCH_NORMAL,
        14.5f, localeName, m_bodyFormat.GetAddressOf());
    if (m_bodyFormat) {
        m_bodyFormat->SetWordWrapping(DWRITE_WORD_WRAPPING_WRAP);
        m_bodyFormat->SetLineSpacing(DWRITE_LINE_SPACING_METHOD_PROPORTIONAL, 1.5f, 1.15f);
    }

    m_btnFormat.Reset();
    m_dwriteFactory->CreateTextFormat(
        fontFamily, nullptr, DWRITE_FONT_WEIGHT_SEMI_BOLD,
        DWRITE_FONT_STYLE_NORMAL, DWRITE_FONT_STRETCH_NORMAL,
        12.5f, localeName, m_btnFormat.GetAddressOf());
    if (m_btnFormat) {
        m_btnFormat->SetTextAlignment(DWRITE_TEXT_ALIGNMENT_CENTER);
        m_btnFormat->SetParagraphAlignment(DWRITE_PARAGRAPH_ALIGNMENT_CENTER);
        m_btnFormat->SetWordWrapping(DWRITE_WORD_WRAPPING_NO_WRAP);
    }
}

float QuickTranslatePopupWindow::measureBadgeTextWidth(const std::wstring& text) const {
    if (!m_dwriteFactory || !m_badgeFormat || text.empty()) {
        return 42.0f;
    }
    Microsoft::WRL::ComPtr<IDWriteTextLayout> layout;
    if (SUCCEEDED(m_dwriteFactory->CreateTextLayout(
            text.c_str(), static_cast<UINT32>(text.size()),
            m_badgeFormat.Get(), 260.0f, 24.0f, layout.GetAddressOf())) &&
        layout) {
        DWRITE_TEXT_METRICS tm{};
        if (SUCCEEDED(layout->GetMetrics(&tm))) {
            return tm.widthIncludingTrailingWhitespace;
        }
    }
    return static_cast<float>(text.size()) * 11.0f;
}

void QuickTranslatePopupWindow::presentLoadingOnUiThread(
    uint64_t requestId,
    const std::string& sourceText,
    bool fromClipboard,
    const std::string& providerLabel,
    const std::string& sourcePref,
    const std::string& targetPref,
    const std::string& effectiveTarget,
    POINT anchorPt,
    bool preserveManualEdit) {
    if (m_shuttingDown.load(std::memory_order_acquire)) return;
    if (requestId < m_activeUiRequestId) return;

    ensureWindowCreated();
    HWND hwnd = m_hwnd.load(std::memory_order_acquire);
    if (!hwnd || !IsWindow(hwnd)) return;

    cancelDebounceTranslation();
    const bool wasVisible = (IsWindowVisible(hwnd) != FALSE);
    m_activeUiRequestId = requestId;
    m_sourceTextUtf8 = sourceText;
    // 用户正在编辑时（编辑后重新翻译/切换语种/重试），不要把原文输入框覆写回旧值
    if (!preserveManualEdit && m_sourceEditHwnd && IsWindow(m_sourceEditHwnd)) {
        setSourceEditTextProgrammatically(sourceText, false);
    }
    if (!preserveManualEdit) {
        m_manualInput = false;
        m_pinned = false;
        m_programmaticEditUpdate = false;
        m_editImeComposing = false;
        m_swallowReturnChar = false;
    }
    m_translatedTextUtf8.clear();
    m_loadingStageTextUtf8.clear();
    m_errorTextUtf8.clear();
    m_providerLabelUtf8 = providerLabel;
    hideProviderTip();
    m_providerDetailUtf8.clear();
    m_dictPhoneticUtf8.clear();
    m_dictSummaryUtf8.clear();
    m_dictLayout.Reset();
    m_isSavedInVocab = tools3000::core::translate::TranslateVault::instance().isInVocab(sourceText);
    if (!preserveManualEdit) {
        m_sourceLangPref = sourcePref.empty() ? "auto" : sourcePref;
    }
    m_targetLangPref = targetPref.empty() ? "auto" : targetPref;
    if (!effectiveTarget.empty() && effectiveTarget != m_effectiveTargetLang && !m_effectiveTargetLang.empty()) {
        m_lastDistinctTarget = m_effectiveTargetLang;
    }
    m_effectiveTargetLang = effectiveTarget.empty() ? "zh-CN" : effectiveTarget;
    m_detectedSourceLang = (m_sourceLangPref != "auto") ? m_sourceLangPref : std::string();
    m_fromClipboard = fromClipboard && !preserveManualEdit;
    m_copiedFeedbackActive = false;
    m_pressedButton = HitButton::None;
    m_loadingFrame = 0;
    m_scrollY = 0.0f;
    m_anchorPt = anchorPt;
    m_state.store(PopupState::Loading, std::memory_order_release);

    // 浮窗当前已可见（例如原地切换目标语种/互译/重试）时保持当前位置不跳动
    const bool shouldReposition = !wasVisible;
    rebuildTextFormats();
    rebuildLayoutsAndResize(shouldReposition);
    SetForegroundWindow(hwnd);
    SetTimer(hwnd, kTimerLoadingAnim, 50, nullptr);
    render();
}

void QuickTranslatePopupWindow::presentEmptyOnUiThread(uint64_t requestId, POINT anchorPt) {
    if (m_shuttingDown.load(std::memory_order_acquire)) return;
    if (requestId < m_activeUiRequestId) return;

    ensureWindowCreated();
    HWND hwnd = m_hwnd.load(std::memory_order_acquire);
    if (!hwnd || !IsWindow(hwnd)) return;

    cancelDebounceTranslation();
    const bool wasVisible = (IsWindowVisible(hwnd) != FALSE);
    m_activeUiRequestId = requestId;
    m_sourceTextUtf8.clear();
    m_dictPhoneticUtf8.clear();
    m_dictSummaryUtf8.clear();
    m_dictLayout.Reset();
    m_isSavedInVocab = false;
    m_translatedTextUtf8.clear();
    m_loadingStageTextUtf8.clear();
    m_errorTextUtf8.clear();
    m_detectedSourceLang.clear();
    std::string cfgSource = "auto";
    std::string cfgTarget = "auto";
    loadQuickLanguagePrefs(cfgSource, cfgTarget);
    m_sourceLangPref = cfgSource;
    m_targetLangPref = cfgTarget;
    const auto& svc = tools3000::core::translate::TranslationService::instance();
    const auto settings = svc.loadSettings();
    const bool lockTarget = (m_targetLangPref != "auto");
    m_effectiveTargetLang = lockTarget
        ? m_targetLangPref
        : tools3000::core::translate::TranslationService::resolveEffectiveTargetLanguage(
              {std::string()},
              settings.targetLang,
              settings.secondaryTargetLang,
              tools3000::core::UiI18n::getEffectiveLanguageTag());
    if (m_effectiveTargetLang.empty() || m_effectiveTargetLang == "auto") {
        m_effectiveTargetLang = "zh-CN";
    }
    m_providerLabelUtf8 = formatProviderDisplayLabel(settings);
    hideProviderTip();
    m_providerDetailUtf8.clear();
    m_manualInput = false;
    m_pinned = false;
    m_fromClipboard = false;
    m_copiedFeedbackActive = false;
    m_programmaticEditUpdate = false;
    m_editImeComposing = false;
    m_swallowReturnChar = false;
    m_loadingFrame = 0;
    m_scrollY = 0.0f;
    m_anchorPt = anchorPt;
    setSourceEditTextProgrammatically({}, false);
    m_state.store(PopupState::Empty, std::memory_order_release);

    const bool shouldReposition = !wasVisible;
    rebuildTextFormats();
    rebuildLayoutsAndResize(shouldReposition);
    SetForegroundWindow(hwnd);
    render();
    focusSourceEdit();
}

void QuickTranslatePopupWindow::updateLoadingStageOnUiThread(
    uint64_t requestId,
    const std::string& stageTextUtf8,
    const std::string& updatedProviderLabel) {
    if (m_shuttingDown.load(std::memory_order_acquire)) return;
    if (requestId != m_activeUiRequestId) return;
    if (m_state.load(std::memory_order_acquire) != PopupState::Loading) return;
    HWND hwnd = m_hwnd.load(std::memory_order_acquire);
    if (!hwnd || !IsWindow(hwnd) || !IsWindowVisible(hwnd)) return;

    m_loadingStageTextUtf8 = stageTextUtf8;
    if (!updatedProviderLabel.empty()) {
        m_providerLabelUtf8 = updatedProviderLabel;
    }
    rebuildLayoutsAndResize(false);
    render();
}

void QuickTranslatePopupWindow::presentResultOnUiThread(
    uint64_t requestId,
    const std::string& translatedText,
    const std::string& detectedSourceLang,
    const std::string& effectiveTargetLang,
    const std::string& providerLabel,
    const std::string& providerDetail) {
    if (m_shuttingDown.load(std::memory_order_acquire)) return;
    if (requestId != m_activeUiRequestId) return;
    HWND hwnd = m_hwnd.load(std::memory_order_acquire);
    if (!hwnd || !IsWindow(hwnd) || m_state.load(std::memory_order_acquire) == PopupState::Hidden) {
        return;
    }

    KillTimer(hwnd, kTimerLoadingAnim);
    m_translatedTextUtf8 = translatedText;
    m_errorTextUtf8.clear();
    if (!detectedSourceLang.empty()) {
        m_detectedSourceLang = tools3000::core::translate::TranslationService::canonicalizeLanguageCode(detectedSourceLang);
    }
    if (!effectiveTargetLang.empty()) {
        m_effectiveTargetLang = tools3000::core::translate::TranslationService::canonicalizeLanguageCode(effectiveTargetLang);
    }
    m_providerLabelUtf8 = providerLabel;
    m_providerDetailUtf8 = providerDetail;
    m_scrollY = 0.0f;
    m_state.store(PopupState::Ready, std::memory_order_release);

    rebuildLayoutsAndResize(false);
    render();
}

void QuickTranslatePopupWindow::presentErrorOnUiThread(
    uint64_t requestId,
    const std::string& errorMessage,
    const std::string& providerLabel) {
    if (m_shuttingDown.load(std::memory_order_acquire)) return;
    if (requestId != m_activeUiRequestId) return;
    HWND hwnd = m_hwnd.load(std::memory_order_acquire);
    if (!hwnd || !IsWindow(hwnd) || m_state.load(std::memory_order_acquire) == PopupState::Hidden) {
        return;
    }

    KillTimer(hwnd, kTimerLoadingAnim);
    m_errorTextUtf8 = errorMessage;
    m_providerLabelUtf8 = providerLabel;
    hideProviderTip();
    m_providerDetailUtf8.clear();
    m_scrollY = 0.0f;
    m_state.store(PopupState::Error, std::memory_order_release);

    rebuildLayoutsAndResize(false);
    render();
}

void QuickTranslatePopupWindow::presentDictPreviewOnUiThread(
    uint64_t requestId,
    const std::string& phoneticLine,
    const std::string& summaryLine) {
    if (m_shuttingDown.load(std::memory_order_acquire)) return;
    if (requestId != m_activeUiRequestId) return;
    HWND hwnd = m_hwnd.load(std::memory_order_acquire);
    if (!hwnd || !IsWindow(hwnd) || m_state.load(std::memory_order_acquire) == PopupState::Hidden) {
        return;
    }

    m_dictPhoneticUtf8 = phoneticLine;
    m_dictSummaryUtf8 = summaryLine;
    rebuildLayoutsAndResize(false);
    render();
}

void QuickTranslatePopupWindow::startAsyncWordLookup(
    uint64_t requestId,
    const std::string& cleanedWord,
    std::shared_ptr<std::atomic<bool>> cancelFlag) {
    std::thread([this, requestId, cleanedWord, cancelFlag]() {
        if ((cancelFlag && cancelFlag->load(std::memory_order_acquire)) ||
            m_shuttingDown.load(std::memory_order_acquire)) {
            return;
        }
        const auto lookup = tools3000::core::translate::TranslateDictionary::lookupWord(cleanedWord, 4500);
        if (!lookup.success ||
            (cancelFlag && cancelFlag->load(std::memory_order_acquire)) ||
            m_shuttingDown.load(std::memory_order_acquire)) {
            return;
        }

        std::string phonetic;
        if (!lookup.phoneticUs.empty() && !lookup.phoneticUk.empty() && lookup.phoneticUs != lookup.phoneticUk) {
            phonetic = "US " + lookup.phoneticUs + " / UK " + lookup.phoneticUk;
        } else if (!lookup.phoneticUs.empty()) {
            phonetic = lookup.phoneticUs;
        } else if (!lookup.phoneticUk.empty()) {
            phonetic = lookup.phoneticUk;
        }

        std::string summary;
        if (!phonetic.empty()) {
            summary = phonetic;
        }
        if (!lookup.meanings.empty()) {
            const auto& m = lookup.meanings[0];
            if (!m.definitions.empty()) {
                if (!summary.empty()) summary += "  ";
                if (!m.partOfSpeech.empty()) {
                    summary += "[" + m.partOfSpeech + "] ";
                }
                summary += m.definitions[0];
            }
        }
        if (summary.empty()) return;

        tools3000::core::MainThreadDispatcher::instance().post(
            [this, requestId, phonetic = std::move(phonetic), summary = std::move(summary)]() {
                presentDictPreviewOnUiThread(requestId, phonetic, summary);
            });
    }).detach();
}

void QuickTranslatePopupWindow::setOpenTranslatorWindowCallback(OpenTranslatorWindowCallback cb) {
    std::lock_guard lock(m_callbackMutex);
    m_openTranslatorCb = std::move(cb);
}

void QuickTranslatePopupWindow::reloadTheme() {
    HWND hwnd = m_hwnd.load(std::memory_order_acquire);
    if (hwnd && IsWindow(hwnd) && IsWindowVisible(hwnd)) {
        rebuildTextFormats();
        rebuildLayoutsAndResize(false);
        render();
    }
}

void QuickTranslatePopupWindow::hide() {
    {
        std::lock_guard lock(m_workerMutex);
        cancelActiveWorkerLocked();
    }
    tools3000::core::translate::TtsPlayer::instance().stop();
    m_state.store(PopupState::Hidden, std::memory_order_release);
    m_pinned = false;
    m_menuOpen = false;
    m_copiedFeedbackActive = false;
    m_manualInput = false;
    m_programmaticEditUpdate = false;
    m_editImeComposing = false;
    m_swallowReturnChar = false;
    m_hoveredButton = HitButton::None;
    hideProviderTip();
    m_isSavedInVocab = false;
    m_hoveredButton = HitButton::None;
    m_pressedButton = HitButton::None;
    m_providerDetailUtf8.clear();
    m_dictPhoneticUtf8.clear();
    m_dictSummaryUtf8.clear();
    if (HWND hwnd = m_hwnd.load(std::memory_order_acquire); hwnd && IsWindow(hwnd)) {
        if (GetCapture() == hwnd) {
            ReleaseCapture();
        }
        KillTimer(hwnd, kTimerLoadingAnim);
        KillTimer(hwnd, kTimerCopyReset);
        cancelDebounceTranslation();
        ShowWindow(hwnd, SW_HIDE);
    }
    discardDeviceResources();
    m_bodyLayout.Reset();
    m_dictLayout.Reset();
}

bool QuickTranslatePopupWindow::isVisible() const noexcept {
    HWND hwnd = m_hwnd.load(std::memory_order_acquire);
    return hwnd && IsWindow(hwnd) && IsWindowVisible(hwnd) != FALSE;
}

QuickTranslatePopupWindow::HitButton QuickTranslatePopupWindow::hitTestButton(POINT clientPt) const noexcept {
    const float x = static_cast<float>(clientPt.x) / (std::max)(0.5f, m_dpiScale);
    const float y = static_cast<float>(clientPt.y) / (std::max)(0.5f, m_dpiScale);
    if (pointInD2DRect(m_sourceLangRect, x, y)) return HitButton::SourceLang;
    if (pointInD2DRect(m_swapLangRect, x, y)) return HitButton::SwapLang;
    if (pointInD2DRect(m_targetLangRect, x, y)) return HitButton::TargetLang;
    if (pointInD2DRect(m_closeBtnRect, x, y)) return HitButton::Close;
    if (pointInD2DRect(m_pinBtnRect, x, y)) return HitButton::Pin;
    if (hasRawSourceInput() && pointInD2DRect(m_clearSourceBtnRect, x, y)) {
        return HitButton::ClearSource;
    }
    if (pointInD2DRect(m_speakBtnRect, x, y)) return HitButton::Speak;
    if (pointInD2DRect(m_vocabBtnRect, x, y)) return HitButton::ToggleVocab;
    if (pointInD2DRect(m_expandBtnRect, x, y)) return HitButton::OpenFullWindow;
    if (m_state.load(std::memory_order_acquire) == PopupState::Ready && pointInD2DRect(m_copyBtnRect, x, y)) {
        return HitButton::Copy;
    }
    if ((m_state.load(std::memory_order_acquire) == PopupState::Ready ||
         m_state.load(std::memory_order_acquire) == PopupState::Error ||
         m_state.load(std::memory_order_acquire) == PopupState::Empty ||
         m_state.load(std::memory_order_acquire) == PopupState::Pending) &&
        pointInD2DRect(m_retryBtnRect, x, y)) {
        return HitButton::Retry;
    }
    if (!m_providerDetailUtf8.empty() &&
        m_providerRect.right > m_providerRect.left + 20.0f &&
        pointInD2DRect(m_providerRect, x, y)) {
        return HitButton::ProviderBadge;
    }
    return HitButton::None;
}

D2D1_RECT_F QuickTranslatePopupWindow::buttonRectFor(HitButton btn) const noexcept {
    switch (btn) {
        case HitButton::SourceLang:     return m_sourceLangRect;
        case HitButton::SwapLang:       return m_swapLangRect;
        case HitButton::TargetLang:     return m_targetLangRect;
        case HitButton::Close:          return m_closeBtnRect;
        case HitButton::Pin:            return m_pinBtnRect;
        case HitButton::ClearSource:    return m_clearSourceBtnRect;
        case HitButton::Speak:          return m_speakBtnRect;
        case HitButton::ToggleVocab:    return m_vocabBtnRect;
        case HitButton::OpenFullWindow: return m_expandBtnRect;
        case HitButton::Copy:           return m_copyBtnRect;
        case HitButton::Retry:          return m_retryBtnRect;
        default:                        return D2D1::RectF(0.0f, 0.0f, 0.0f, 0.0f);
    }
}

bool QuickTranslatePopupWindow::isButtonHitWithSlop(HitButton btn, POINT clientPt, float slopDip) const noexcept {
    if (!isActionableButton(btn)) return false;
    const PopupState st = m_state.load(std::memory_order_acquire);
    if (btn == HitButton::Copy && st != PopupState::Ready) return false;
    if (btn == HitButton::Retry && st == PopupState::Loading) return false;
    const HitButton strictHit = hitTestButton(clientPt);
    if (strictHit == btn) return true;
    if (isActionableButton(strictHit) && strictHit != btn) return false;
    const D2D1_RECT_F rc = buttonRectFor(btn);
    if (rc.right <= rc.left || rc.bottom <= rc.top) return false;
    const float safeScale = (std::max)(0.5f, m_dpiScale);
    const float x = static_cast<float>(clientPt.x) / safeScale;
    const float y = static_cast<float>(clientPt.y) / safeScale;
    const float slop = (std::max)(0.0f, slopDip);
    return x >= rc.left - slop && x <= rc.right + slop &&
           y >= rc.top - slop && y <= rc.bottom + slop;
}

void QuickTranslatePopupWindow::executeButtonAction(HitButton btn) {
    switch (btn) {
        case HitButton::SourceLang:     showSourceLanguageMenu(); break;
        case HitButton::SwapLang:       swapLanguages(); break;
        case HitButton::TargetLang:     showTargetLanguageMenu(); break;
        case HitButton::Close:          hide(); break;
        case HitButton::Pin:            m_pinned = !m_pinned; render(); break;
        case HitButton::Copy:           copyTranslationToClipboard(); break;
        case HitButton::Retry:          triggerRetry(); break;
        case HitButton::ClearSource:    clearSourceAndTranslation(); break;
        case HitButton::Speak:          triggerSpeak(); break;
        case HitButton::ToggleVocab:    toggleSaveToVocab(); break;
        case HitButton::OpenFullWindow: openInFullTranslatorWindow(); break;
        default: break;
    }
}

void QuickTranslatePopupWindow::copyTranslationToClipboard() {
    if (m_state.load(std::memory_order_acquire) != PopupState::Ready || m_translatedTextUtf8.empty()) {
        return;
    }
    HWND hwnd = m_hwnd.load(std::memory_order_acquire);
    if (tools3000::core::WinUtils::copyToClipboard(m_translatedTextUtf8, hwnd)) {
        m_copiedFeedbackActive = true;
        if (hwnd && IsWindow(hwnd)) {
            SetTimer(hwnd, kTimerCopyReset, 1500, nullptr);
        }
        render();
        tools3000::core::EventBus::instance().publish(tools3000::core::ShowToastEvent{
            tools3000::core::trWCstr(L"已复制译文到剪贴板", L"Translation copied to clipboard")});
    }
}

void QuickTranslatePopupWindow::triggerRetry() {
    if (!m_manualInput && QuickTranslateZhConvertHelper::isZhConvertTargetCode(m_targetLangPref) &&
        m_state.load(std::memory_order_acquire) == PopupState::Ready) {
        replaceSourceSelection();
        return;
    }
    if (m_sourceEditHwnd && IsWindow(m_sourceEditHwnd)) {
        translateSourceEditNow(/*bypassCache=*/true);
        return;
    }
    if (m_sourceTextUtf8.empty()) return;
    translateTextAsync(
        m_sourceTextUtf8, m_fromClipboard, m_anchorPt,
        /*bypassCache=*/true, m_targetLangPref, m_sourceLangPref);
}

void QuickTranslatePopupWindow::triggerSpeak() {
    if (m_sourceTextUtf8.empty() && m_translatedTextUtf8.empty()) return;
    const bool isWord = tools3000::core::translate::TranslateDictionary::isLookupEligibleWord(m_sourceTextUtf8);
    if (isWord) {
        tools3000::core::translate::TtsPlayer::instance().speakAsync(m_sourceTextUtf8, "en-US", 0);
        return;
    }
    if (m_state.load(std::memory_order_acquire) == PopupState::Ready && !m_translatedTextUtf8.empty()) {
        tools3000::core::translate::TtsPlayer::instance().speakAsync(m_translatedTextUtf8, m_effectiveTargetLang, 0);
    } else if (!m_sourceTextUtf8.empty()) {
        tools3000::core::translate::TtsPlayer::instance().speakAsync(m_sourceTextUtf8, m_detectedSourceLang, 0);
    }
}

void QuickTranslatePopupWindow::toggleSaveToVocab() {
    if (m_sourceTextUtf8.empty()) return;
    bool savedNow = false;
    const std::string translation = m_translatedTextUtf8;
    const bool ok = tools3000::core::translate::TranslateVault::instance().toggleVocab(
        m_sourceTextUtf8,
        m_dictPhoneticUtf8,
        translation,
        m_dictSummaryUtf8,
        &savedNow,
        m_detectedSourceLang,
        m_effectiveTargetLang);
    if (ok) {
        m_isSavedInVocab = savedNow;
        render();
        const bool zh = tools3000::core::isUiLanguageChinese();
        const wchar_t* msg = savedNow
            ? tools3000::core::trWCstrFor(zh, L"已收藏到生词本", L"Saved to vocabulary")
            : tools3000::core::trWCstrFor(zh, L"已从生词本移出", L"Removed from vocabulary");
        tools3000::core::EventBus::instance().publish(tools3000::core::ShowToastEvent{msg});
    }
}

void QuickTranslatePopupWindow::openInFullTranslatorWindow() {
    OpenTranslatorWindowCallback cb;
    {
        std::lock_guard lock(m_callbackMutex);
        cb = m_openTranslatorCb;
    }
    const std::string srcText = m_sourceTextUtf8;
    const std::string srcLang = m_sourceLangPref;
    const std::string dstLang = m_effectiveTargetLang;
    if (cb) {
        if (!m_pinned) {
            hide();
        }
        cb(srcText, srcLang, dstLang);
    } else {
        LOG_WARN("QuickTranslatePopupWindow: openTranslatorWindow callback not registered");
    }
}

void QuickTranslatePopupWindow::applyLanguageSelection(
    const std::string& nextSourcePref,
    const std::string& nextTargetPref,
    bool swapTextWithResult) {
    const std::string safeSrc = nextSourcePref.empty() ? "auto" : nextSourcePref;
    const std::string safeDst = nextTargetPref.empty() ? "auto" : nextTargetPref;
    cancelDebounceTranslation();
    saveQuickLanguagePrefs(safeSrc, safeDst);

    std::string textToTranslate = m_sourceTextUtf8;
    if (m_sourceEditHwnd && IsWindow(m_sourceEditHwnd)) {
        textToTranslate = sanitizeAndTrimInput(readSourceEditUtf8());
    }
    if (textToTranslate.empty()) {
        m_sourceLangPref = safeSrc;
        m_targetLangPref = safeDst;
        if (safeDst != "auto") {
            m_effectiveTargetLang = safeDst;
        }
        rebuildLayoutsAndResize(false);
        render();
        return;
    }
    if (swapTextWithResult &&
        m_state.load(std::memory_order_acquire) == PopupState::Ready &&
        !m_translatedTextUtf8.empty() &&
        m_translatedTextUtf8 != textToTranslate) {
        textToTranslate = m_translatedTextUtf8;
        if (m_sourceEditHwnd && IsWindow(m_sourceEditHwnd)) {
            setSourceEditTextProgrammatically(textToTranslate, false);
        }
    }

    LOG_INFO("QuickTranslate language updated: src={} -> {}, dst={} -> {}, swapText={}",
             m_sourceLangPref, safeSrc, m_targetLangPref, safeDst, swapTextWithResult);

    m_sourceLangPref = safeSrc;
    m_targetLangPref = safeDst;
    translateTextAsync(
        textToTranslate, m_fromClipboard, m_anchorPt,
        /*bypassCache=*/false, safeDst, safeSrc,
        /*preserveManualEdit=*/true);
}

void QuickTranslatePopupWindow::swapLanguages() {
    std::string currentSource = m_sourceTextUtf8;
    if (m_sourceEditHwnd && IsWindow(m_sourceEditHwnd)) {
        currentSource = sanitizeAndTrimInput(readSourceEditUtf8());
    }
    if (currentSource.empty()) return;
    if (QuickTranslateZhConvertHelper::isZhConvertTargetCode(m_targetLangPref)) {
        const std::string nextTarget = QuickTranslateZhConvertHelper::swapZhConvertTargetCode(
            m_targetLangPref, m_effectiveTargetLang);
        applyLanguageSelection("auto", nextTarget, /*swapTextWithResult=*/true);
        return;
    }
    const auto settings = tools3000::core::translate::TranslationService::instance().loadSettings();
    const bool explicitSourceBefore = (m_sourceLangPref != "auto");
    const LanguagePair next = computeSwappedLanguagePair(
        m_sourceLangPref,
        m_effectiveTargetLang,
        m_lastDistinctTarget,
        settings.targetLang,
        settings.secondaryTargetLang,
        tools3000::core::UiI18n::getEffectiveLanguageTag());
    applyLanguageSelection(next.sourceLang, next.targetLang, /*swapTextWithResult=*/explicitSourceBefore);
}

void QuickTranslatePopupWindow::showSourceLanguageMenu() {
    HWND hwnd = m_hwnd.load(std::memory_order_acquire);
    if (!hwnd || !IsWindow(hwnd)) return;

    HMENU menu = CreatePopupMenu();
    if (!menu) return;

    const bool zh = tools3000::core::isUiLanguageChinese();
    AppendMenuW(
        menu,
        MF_STRING | (m_sourceLangPref == "auto" ? MF_CHECKED : MF_UNCHECKED),
        kMenuIdAuto,
        zh ? L"自动检测语言" : L"Auto-detect language");
    AppendMenuW(menu, MF_SEPARATOR, 0, nullptr);

    for (size_t i = 0; i < kSupportedLanguages.size(); ++i) {
        const auto& entry = kSupportedLanguages[i];
        const bool checked = (m_sourceLangPref == entry.code);
        AppendMenuW(
            menu,
            MF_STRING | (checked ? MF_CHECKED : MF_UNCHECKED),
            static_cast<UINT>(kMenuIdLangBase + i),
            zh ? entry.zhMenu : entry.enMenu);
    }

    POINT screenPt{
        static_cast<LONG>(std::lround(m_sourceLangRect.left * m_dpiScale)),
        static_cast<LONG>(std::lround((m_sourceLangRect.bottom + 3.0f) * m_dpiScale))};
    ClientToScreen(hwnd, &screenPt);

    m_menuOpen = true;
    SetForegroundWindow(hwnd);
    const UINT cmd = static_cast<UINT>(TrackPopupMenuEx(
        menu,
        TPM_LEFTALIGN | TPM_TOPALIGN | TPM_RETURNCMD | TPM_RIGHTBUTTON,
        screenPt.x, screenPt.y, hwnd, nullptr));
    DestroyMenu(menu);
    m_menuOpen = false;
    SetForegroundWindow(hwnd);

    if (cmd == kMenuIdAuto) {
        applyLanguageSelection("auto", m_targetLangPref);
    } else if (cmd >= kMenuIdLangBase && cmd < kMenuIdLangBase + kSupportedLanguages.size()) {
        const auto& chosen = kSupportedLanguages[cmd - kMenuIdLangBase];
        // 若所选源语种恰与当前锁定的目标语种相同，自动把目标切换为对偶语种避免同语种空翻
        std::string nextTarget = m_targetLangPref;
        if (nextTarget == chosen.code) {
            const auto settings = tools3000::core::translate::TranslationService::instance().loadSettings();
            const LanguagePair swapped = computeSwappedLanguagePair(
                "auto", chosen.code, m_lastDistinctTarget,
                settings.targetLang, settings.secondaryTargetLang,
                tools3000::core::UiI18n::getEffectiveLanguageTag());
            nextTarget = swapped.targetLang;
        }
        applyLanguageSelection(chosen.code, nextTarget);
    }
}

void QuickTranslatePopupWindow::showTargetLanguageMenu() {
    HWND hwnd = m_hwnd.load(std::memory_order_acquire);
    if (!hwnd || !IsWindow(hwnd)) return;

    HMENU menu = CreatePopupMenu();
    if (!menu) return;

    const bool zh = tools3000::core::isUiLanguageChinese();
    AppendMenuW(
        menu,
        MF_STRING | (m_targetLangPref == "auto" ? MF_CHECKED : MF_UNCHECKED),
        kMenuIdAuto,
        zh ? L"智能自动（按设置双向互译）" : L"Smart Auto (Bidirectional)");
    AppendMenuW(menu, MF_SEPARATOR, 0, nullptr);

    for (size_t i = 0; i < kSupportedLanguages.size(); ++i) {
        const auto& entry = kSupportedLanguages[i];
        const bool checked = (m_targetLangPref != "auto" && m_targetLangPref == entry.code);
        AppendMenuW(
            menu,
            MF_STRING | (checked ? MF_CHECKED : MF_UNCHECKED),
            static_cast<UINT>(kMenuIdLangBase + i),
            zh ? entry.zhMenu : entry.enMenu);
    }

    QuickTranslateZhConvertHelper::appendMenuItems(menu, m_targetLangPref, zh);

    AppendMenuW(menu, MF_SEPARATOR, 0, nullptr);
    AppendMenuW(
        menu,
        MF_STRING,
        kMenuIdOpenSettings,
        zh ? L"打开翻译引擎与互译设置..." : L"Open Translation Settings...");

    POINT screenPt{
        static_cast<LONG>(std::lround(m_targetLangRect.left * m_dpiScale)),
        static_cast<LONG>(std::lround((m_targetLangRect.bottom + 3.0f) * m_dpiScale))};
    ClientToScreen(hwnd, &screenPt);

    m_menuOpen = true;
    SetForegroundWindow(hwnd);
    const UINT cmd = static_cast<UINT>(TrackPopupMenuEx(
        menu,
        TPM_LEFTALIGN | TPM_TOPALIGN | TPM_RETURNCMD | TPM_RIGHTBUTTON,
        screenPt.x, screenPt.y, hwnd, nullptr));
    DestroyMenu(menu);
    m_menuOpen = false;
    SetForegroundWindow(hwnd);

    if (const std::string zhTarget = QuickTranslateZhConvertHelper::resolveMenuCommand(cmd); !zhTarget.empty()) {
        applyLanguageSelection("auto", zhTarget);
    } else if (cmd == kMenuIdAuto) {
        applyLanguageSelection(m_sourceLangPref, "auto");
    } else if (cmd >= kMenuIdLangBase && cmd < kMenuIdLangBase + kSupportedLanguages.size()) {
        const auto& chosen = kSupportedLanguages[cmd - kMenuIdLangBase];
        // 若用户显式选了目标语种且与当前显式源语种撞车，自动把源切回自动检测避免空翻
        const std::string nextSource = (m_sourceLangPref == chosen.code) ? std::string("auto") : m_sourceLangPref;
        applyLanguageSelection(nextSource, chosen.code);
    } else if (cmd == kMenuIdOpenSettings) {
        if (!m_pinned) {
            hide();
        }
        tools3000::core::EventBus::instance().publish(tools3000::core::ActionOpenTranslateSettingsEvent{});
    }
}

void QuickTranslatePopupWindow::hideProviderTip() {
    if (!m_providerTip) return;
    HWND tip = m_providerTip;
    m_providerTip = nullptr;
    DestroyWindow(tip);
    m_providerTipText.clear();
}

void QuickTranslatePopupWindow::showProviderTip() {
    HWND owner = m_hwnd.load(std::memory_order_acquire);
    if (!owner || m_providerTip || state() != PopupState::Ready || m_providerDetailUtf8.empty()) return;

    // An owned popup stays above the native EDIT without taking its keyboard focus.
    RECT card{};
    MONITORINFO mi{sizeof(mi)};
    if (!GetWindowRect(owner, &card) ||
        !GetMonitorInfoW(MonitorFromWindow(owner, MONITOR_DEFAULTTONEAREST), &mi)) return;
    const RECT& work = mi.rcWork;
    const LONG gap = std::lround(6.0f * m_dpiScale);
    const LONG pad = std::lround(10.0f * m_dpiScale);
    m_providerTipText = tools3000::core::WinUtils::utf8ToWstring(m_providerDetailUtf8);
    HDC dc = GetDC(owner);
    if (!dc) return;
    HGDIOBJ old = SelectObject(dc, m_editFont);
    RECT bounds{0, 0, (std::min)(std::lround(400.0f * m_dpiScale), work.right - work.left - 2 * pad), 0};
    DrawTextW(dc, m_providerTipText.c_str(), -1, &bounds, DT_CALCRECT | DT_WORDBREAK | DT_NOPREFIX);
    SelectObject(dc, old);
    ReleaseDC(owner, dc);
    const LONG width = bounds.right + 2 * pad;
    const LONG height = bounds.bottom + 2 * gap;
    const LONG x = std::clamp(card.left + std::lround(m_providerRect.left * m_dpiScale),
        work.left, (std::max)(work.left, work.right - width));
    const LONG above = card.top - height - gap;
    const LONG y = above >= work.top ? above :
        (std::max)(work.top, (std::min)(card.bottom + gap, work.bottom - height));
    HWND tip = CreateWindowExW(WS_EX_TOPMOST | WS_EX_NOACTIVATE | WS_EX_TOOLWINDOW,
        L"STATIC", m_providerTipText.c_str(), WS_POPUP | SS_NOPREFIX,
        x, y, width, height, owner, nullptr, m_hInstance, nullptr);
    if (!tip) return;
    m_providerTip = tip;
    const auto paint = [](HWND wnd, UINT msg, WPARAM wp, LPARAM lp, UINT_PTR, DWORD_PTR data) -> LRESULT {
        if (msg == WM_NCHITTEST) return HTTRANSPARENT;
        if (msg != WM_PAINT) return DefSubclassProc(wnd, msg, wp, lp);
        auto* self = reinterpret_cast<QuickTranslatePopupWindow*>(data);
        PAINTSTRUCT ps{};
        HDC canvas = BeginPaint(wnd, &ps);
        RECT rc{};
        GetClientRect(wnd, &rc);
        FillRect(canvas, &rc, self->m_editBgBrush);
        FrameRect(canvas, &rc, GetSysColorBrush(COLOR_3DSHADOW));
        InflateRect(&rc, -std::lround(10.0f * self->m_dpiScale), -std::lround(6.0f * self->m_dpiScale));
        HGDIOBJ prev = SelectObject(canvas, self->m_editFont);
        SetBkMode(canvas, TRANSPARENT);
        SetTextColor(canvas, self->m_editTextColor);
        DrawTextW(canvas, self->m_providerTipText.c_str(), -1, &rc, DT_WORDBREAK | DT_NOPREFIX);
        SelectObject(canvas, prev);
        EndPaint(wnd, &ps);
        return 0;
    };
    if (!SetWindowSubclass(tip, paint, 1, reinterpret_cast<DWORD_PTR>(this))) {
        hideProviderTip();
        return;
    }
    ShowWindow(tip, SW_SHOWNOACTIVATE);
    UpdateWindow(tip);
}

LRESULT CALLBACK QuickTranslatePopupWindow::windowProc(HWND hwnd, UINT msg, WPARAM wParam, LPARAM lParam) {
    QuickTranslatePopupWindow* self = nullptr;
    if (msg == WM_NCCREATE) {
        const auto* cs = reinterpret_cast<CREATESTRUCTW*>(lParam);
        self = static_cast<QuickTranslatePopupWindow*>(cs->lpCreateParams);
        SetWindowLongPtrW(hwnd, GWLP_USERDATA, reinterpret_cast<LONG_PTR>(self));
    } else {
        self = reinterpret_cast<QuickTranslatePopupWindow*>(GetWindowLongPtrW(hwnd, GWLP_USERDATA));
    }
    if (self) {
        return self->handleMessage(hwnd, msg, wParam, lParam);
    }
    return DefWindowProcW(hwnd, msg, wParam, lParam);
}

LRESULT QuickTranslatePopupWindow::handleMessage(HWND hwnd, UINT msg, WPARAM wParam, LPARAM lParam) {
    switch (msg) {
        case WM_ERASEBKGND:
            return 1;
        case WM_PAINT: {
            PAINTSTRUCT ps{};
            BeginPaint(hwnd, &ps);
            render();
            EndPaint(hwnd, &ps);
            return 0;
        }
        case WM_TIMER: {
            if (wParam == kTimerLoadingAnim) {
                if (m_state.load(std::memory_order_acquire) == PopupState::Loading) {
                    ++m_loadingFrame;
                    render();
                } else {
                    KillTimer(hwnd, kTimerLoadingAnim);
                }
                return 0;
            }
            if (wParam == kTimerCopyReset) {
                KillTimer(hwnd, kTimerCopyReset);
                m_copiedFeedbackActive = false;
                render();
                return 0;
            }
            if (wParam == kTimerDebounce) {
                // KillTimer cannot remove WM_TIMER messages already queued.
                if (!m_debounceDue || m_editImeComposing || state() != PopupState::Pending) {
                    cancelDebounceTranslation();
                    return 0;
                }
                const auto now = GetTickCount64();
                if (now < m_debounceDue) {
                    SetTimer(hwnd, kTimerDebounce, static_cast<UINT>(m_debounceDue - now), nullptr);
                    return 0;
                }
                translateSourceEditNow(/*bypassCache=*/false);
                return 0;
            }
            break;
        }
        case WM_COMMAND: {
            const UINT id = LOWORD(wParam);
            const UINT code = HIWORD(wParam);
            if (id == kControlIdSourceEdit && code == EN_CHANGE) {
                handleSourceEditChanged();
                return 0;
            }
            break;
        }
        case WM_CTLCOLOREDIT: {
            HDC hdc = reinterpret_cast<HDC>(wParam);
            if (hdc && m_editBgBrush) {
                SetTextColor(hdc, m_editTextColor);
                SetBkColor(hdc, m_editBgColor);
                SetBkMode(hdc, OPAQUE);
                return reinterpret_cast<LRESULT>(m_editBgBrush);
            }
            break;
        }
        case WM_ACTIVATE: {
            if (LOWORD(wParam) == WA_INACTIVE && !m_pinned && !m_menuOpen) {
                hide();
            }
            return 0;
        }
        case WM_KEYDOWN: {
            if (wParam == VK_ESCAPE) {
                hide();
                return 0;
            }
            if (wParam == 'C' && ((GetKeyState(VK_CONTROL) & 0x8000) != 0)) {
                copyTranslationToClipboard();
                return 0;
            }
            break;
        }
        case WM_MOUSEWHEEL: {
            if (m_maxScrollY > 0.0f) {
                const short delta = GET_WHEEL_DELTA_WPARAM(wParam);
                m_scrollY = std::clamp(m_scrollY - static_cast<float>(delta) * 0.45f, 0.0f, m_maxScrollY);
                render();
            }
            return 0;
        }
        case WM_MOUSEMOVE: {
            if (!m_trackingMouseLeave) {
                TRACKMOUSEEVENT tme{sizeof(tme), TME_LEAVE, hwnd, 0};
                TrackMouseEvent(&tme);
                m_trackingMouseLeave = true;
            }
            const POINT pt{GET_X_LPARAM(lParam), GET_Y_LPARAM(lParam)};
            if (m_pressedButton != HitButton::None && (wParam & MK_LBUTTON) == 0) {
                m_pressedButton = HitButton::None;
            }
            const HitButton next = (m_pressedButton != HitButton::None)
                ? (isButtonHitWithSlop(m_pressedButton, pt, 4.0f) ? m_pressedButton : HitButton::None)
                : hitTestButton(pt);
            if (next != m_hoveredButton) {
                if (next == HitButton::ProviderBadge) showProviderTip();
                else hideProviderTip();
                m_hoveredButton = next;
                render();
            }
            return 0;
        }
        case WM_MOUSELEAVE: {
            hideProviderTip();
            m_trackingMouseLeave = false;
            if (m_hoveredButton != HitButton::None) {
                m_hoveredButton = HitButton::None;
                render();
            }
            return 0;
        }
        case WM_ENTERSIZEMOVE: {
            hideProviderTip();
            if (m_draggingWindowMove) {
                SetCursor(tools3000::core::DragCursorUtils::getGrabCursor(true, m_dpiScale));
            }
            return 0;
        }
        case WM_MOVING: {
            if (m_draggingWindowMove) {
                SetCursor(tools3000::core::DragCursorUtils::getGrabCursor(true, m_dpiScale));
            }
            return TRUE;
        }
        case WM_EXITSIZEMOVE: {
            m_draggingWindowMove = false;
            return 0;
        }
        case WM_SETCURSOR: {
            if (m_draggingWindowMove) {
                SetCursor(tools3000::core::DragCursorUtils::getGrabCursor(true, m_dpiScale));
                return TRUE;
            }
            if (LOWORD(lParam) == HTCLIENT) {
                POINT pt{};
                if (GetCursorPos(&pt) && ScreenToClient(hwnd, &pt)) {
                    const HitButton btn = hitTestButton(pt);
                    const bool isClickable = (btn != HitButton::None && btn != HitButton::ProviderBadge);
                    if (isClickable) {
                        SetCursor(LoadCursor(nullptr, IDC_HAND));
                        return TRUE;
                    }
                    const float xDip = static_cast<float>(pt.x) / (std::max)(0.5f, m_dpiScale);
                    const float yDip = static_cast<float>(pt.y) / (std::max)(0.5f, m_dpiScale);
                    if (pointInD2DRect(m_headerDragRect, xDip, yDip)) {
                        SetCursor(tools3000::core::DragCursorUtils::getGrabCursor(false, m_dpiScale));
                        return TRUE;
                    }
                    SetCursor(LoadCursor(nullptr, IDC_ARROW));
                    return TRUE;
                }
            }
            break;
        }
        case WM_LBUTTONDOWN: {
            const POINT pt{GET_X_LPARAM(lParam), GET_Y_LPARAM(lParam)};
            const HitButton btn = hitTestButton(pt);
            if (isActionableButton(btn)) {
                m_pressedButton = btn;
                m_hoveredButton = btn;
                SetCapture(hwnd);
                render();
                return 0;
            }
            const float xDip = static_cast<float>(pt.x) / (std::max)(0.5f, m_dpiScale);
            const float yDip = static_cast<float>(pt.y) / (std::max)(0.5f, m_dpiScale);
            if (pointInD2DRect(m_headerDragRect, xDip, yDip)) {
                m_draggingWindowMove = true;
                SetCursor(tools3000::core::DragCursorUtils::getGrabCursor(true, m_dpiScale));
                ReleaseCapture();
                SendMessageW(hwnd, WM_NCLBUTTONDOWN, HTCAPTION, 0);
                m_draggingWindowMove = false;
                return 0;
            }
            return 0;
        }
        case WM_LBUTTONUP: {
            const HitButton pressed = m_pressedButton;
            m_pressedButton = HitButton::None;
            if (GetCapture() == hwnd) {
                ReleaseCapture();
            }
            if (pressed != HitButton::None) {
                const POINT pt{GET_X_LPARAM(lParam), GET_Y_LPARAM(lParam)};
                m_hoveredButton = hitTestButton(pt);
                if (isButtonHitWithSlop(pressed, pt, 4.0f)) {
                    executeButtonAction(pressed);
                } else {
                    render();
                }
            }
            return 0;
        }
        case WM_CAPTURECHANGED:
        case WM_CANCELMODE: {
            const bool hadPressed = (m_pressedButton != HitButton::None);
            m_pressedButton = HitButton::None;
            if (msg == WM_CANCELMODE && GetCapture() == hwnd) {
                ReleaseCapture();
            }
            if (hadPressed) {
                render();
            }
            return 0;
        }
        case WM_DPICHANGED: {
            hideProviderTip();
            HMONITOR targetMon = nullptr;
            if (const auto* suggested = reinterpret_cast<const RECT*>(lParam)) {
                targetMon = MonitorFromRect(suggested, MONITOR_DEFAULTTONEAREST);
            }
            if (!targetMon) {
                targetMon = MonitorFromWindow(hwnd, MONITOR_DEFAULTTONEAREST);
            }
            const float rawScale = targetMon
                ? tools3000::core::WinUtils::getUiScaleForMonitor(targetMon)
                : tools3000::core::WinUtils::getUiScale(hwnd);
            m_dpiScale = std::clamp(
                rawScale,
                tools3000::core::dpi::MinUserUiScale,
                tools3000::core::dpi::MaxEffectiveUiScale);
            rebuildTextFormats();
            rebuildLayoutsAndResize(false);
            render();
            return 0;
        }
        default:
            break;
    }
    return DefWindowProcW(hwnd, msg, wParam, lParam);
}

}  // namespace tools3000::ui
