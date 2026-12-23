#include "levelup/ui/lobby_activity.hpp"

#include "levelup/ui/lobby_grid_layout.hpp"

#include "levelup/crypto_util.hpp"
#include "levelup/exit_guard.hpp"
#include "levelup/log.hpp"
#include "levelup/net_readiness.hpp"
#include "levelup/rumble_switch.hpp"
#include "levelup/ui/input_swap_defer.hpp"
#include "levelup/ui/levelup_stream_view.hpp"
#include "levelup/ui/virtual_keyboard_overlay.hpp"
#include "levelup/ui_feedback.hpp"
#include "levelup/ytcx_client.hpp"

#include <Settings.hpp>
#include <borealis/core/touch/tap_gesture.hpp>
#include <stb_image.h>

#include <algorithm>
#include <chrono>
#include <cmath>
#include <cstdio>
#include <cstring>
#include <functional>
#include <mutex>
#include <unordered_map>

#ifdef __SWITCH__
#include <forwarder_maker.hpp>
#include <switch.h>
#endif

namespace levelup::ui {

namespace {

class TranslucentModalActivity : public brls::Activity {
  public:
    explicit TranslucentModalActivity(brls::View* view) : brls::Activity(view) {}

    bool isTranslucent() override {
        return true;
    }

    float getShowAnimationDuration(brls::TransitionAnimation) override {
        return 0.0f;
    }
};

/// Lobby search: draws the same on-screen keyboard used in stream, but edits a
/// local UTF-8 string instead of sending remote VK keystrokes. No system IME is
/// needed (Gizlet / dArkOS have none by default).
class LobbyKeyboardView : public brls::Box {
  public:
    LobbyKeyboardView(std::shared_ptr<VirtualKeyboardOverlay> keyboard, bool dark)
        : brls::Box(brls::Axis::COLUMN),
          m_keyboard(std::move(keyboard)),
          m_dark(dark) {}

    void draw(NVGcontext* vg,
              float x,
              float y,
              float width,
              float height,
              brls::Style style,
              brls::FrameContext* ctx) override {
        (void)style;
        (void)ctx;
        if (!vg || !m_keyboard) {
            return;
        }
        const LobbyPalette& pal = currentLobbyPalette(m_dark);
        nvgBeginPath(vg);
        nvgRect(vg, x, y, width, height);
        nvgFillColor(vg, pal.modalBackdrop);
        nvgFill(vg);

        if (m_keyboard->isOpen()) {
            m_keyboard->update(x, y, width, height);
        }

        const bool compact = height < 520.0f || width < 760.0f;
        const float padX = compact ? 14.0f : 32.0f;
        const float titleY = y + (compact ? 10.0f : 18.0f);
        const float hintY = titleY + (compact ? 19.0f : 24.0f);
        const float boxY = hintY + (compact ? 19.0f : 24.0f);
        const float boxH = compact ? 34.0f : 42.0f;
        const float boxW = std::max(120.0f, width - padX * 2.0f);
        const int font = brls::Application::getFont(brls::FONT_REGULAR);
        if (font != brls::FONT_INVALID) {
            nvgFontFaceId(vg, font);
            nvgTextAlign(vg, NVG_ALIGN_LEFT | NVG_ALIGN_TOP);
            nvgFontSize(vg, compact ? 15.0f : 19.0f);
            nvgFillColor(vg, pal.inkPrimary);
            nvgText(vg, x + padX, titleY, "搜索游戏", nullptr);
            nvgFontSize(vg, compact ? 10.5f : 12.5f);
            nvgFillColor(vg, pal.inkSecondary);
            nvgText(vg,
                    x + padX,
                    hintY,
                    "输入英文、拼音全拼或首字母（如 yongjiezhi / yjz）；支持中文名关键字",
                    nullptr);

            nvgBeginPath(vg);
            nvgRoundedRect(vg, x + padX, boxY, boxW, boxH, 11.0f);
            nvgFillColor(vg, pal.modalSurface);
            nvgFill(vg);
            nvgStrokeWidth(vg, 1.5f);
            nvgStrokeColor(vg, pal.accent);
            nvgStroke(vg);

            const std::string& query = m_keyboard->text();
            nvgSave(vg);
            nvgScissor(vg, x + padX + 10.0f, boxY, boxW - 20.0f, boxH);
            nvgTextAlign(vg, NVG_ALIGN_LEFT | NVG_ALIGN_MIDDLE);
            nvgFontSize(vg, compact ? 16.0f : 19.0f);
            if (query.empty()) {
                nvgFillColor(vg, pal.inkTertiary);
                nvgText(vg, x + padX + 12.0f, boxY + boxH * 0.5f,
                        "点按下方键盘输入…", nullptr);
            } else {
                nvgFillColor(vg, pal.inkPrimary);
                nvgText(vg, x + padX + 12.0f, boxY + boxH * 0.5f, query.c_str(), nullptr);
                float tb[4] = {0.0f, 0.0f, 0.0f, 0.0f};
                nvgTextBounds(vg, x + padX + 12.0f, boxY + boxH * 0.5f, query.c_str(), nullptr, tb);
                const float cursorX = std::min(tb[2] + 2.0f, x + padX + boxW - 12.0f);
                nvgBeginPath(vg);
                nvgMoveTo(vg, cursorX, boxY + 7.0f);
                nvgLineTo(vg, cursorX, boxY + boxH - 7.0f);
                nvgStrokeColor(vg, pal.accent);
                nvgStrokeWidth(vg, 2.0f);
                nvgStroke(vg);
            }
            nvgRestore(vg);
        }

        if (m_keyboard->isOpen()) {
            m_keyboard->draw(vg, x, y, width, height);
        }
    }

  private:
    std::shared_ptr<VirtualKeyboardOverlay> m_keyboard;
    bool m_dark = false;
};

// Borealis Box::draw() skips culling for Box children, which overflows deko3d's
// 128 KB DynamicCmdSize command buffer when many game card Boxes live inside a ScrollingFrame.
class CulledGridBox : public brls::Box {
  public:
    CulledGridBox() : brls::Box(brls::Axis::COLUMN) {}

    void draw(NVGcontext* vg,
              float x,
              float y,
              float width,
              float height,
              brls::Style style,
              brls::FrameContext* ctx) override {
        brls::Box* parent = this->getParent();
        if (!parent) {
            brls::Box::draw(vg, x, y, width, height, style, ctx);
            return;
        }
        (void)vg;
        (void)x;
        (void)y;
        (void)width;
        (void)height;
        (void)style;

        float top = 0.0f;
        float right = 0.0f;
        float bottom = 0.0f;
        float left = 0.0f;
        parent->getCullingBounds(&top, &right, &bottom, &left);
        top -= 64.0f;
        bottom += 64.0f;

        brls::View* focused = brls::Application::getCurrentFocus();
        brls::View* focusedRow = focused ? focused->getParent() : nullptr;
        brls::View* deferredRow = nullptr;

        for (brls::View* child : this->getChildren()) {
            const float childTop = child->getY();
            const float childBottom = childTop + child->getHeight();
            if (childBottom < top || childTop > bottom) {
                continue;
            }
            if (child == focusedRow) {
                deferredRow = child;
                continue;
            }
            child->frame(ctx);
        }
        if (deferredRow) {
            deferredRow->frame(ctx);
        }
    }
};

// Draws the currently focused card last so its 3D lift & drop shadow sit cleanly above siblings.
class FocusedLastRowBox : public brls::Box {
  public:
    FocusedLastRowBox() : brls::Box(brls::Axis::ROW) {}

    void draw(NVGcontext* vg,
              float x,
              float y,
              float width,
              float height,
              brls::Style style,
              brls::FrameContext* ctx) override {
        (void)vg;
        (void)x;
        (void)y;
        (void)width;
        (void)height;
        (void)style;
        brls::View* focused = brls::Application::getCurrentFocus();
        brls::View* deferred = nullptr;
        for (brls::View* child : this->getChildren()) {
            if (child == focused) {
                deferred = child;
                continue;
            }
            child->frame(ctx);
        }
        if (deferred) {
            deferred->frame(ctx);
        }
    }
};

std::mutex& stbiDecodeMutex() {
    static std::mutex mu;
    return mu;
}

bool decodeDownscaleToRgba(const uint8_t* data,
                           size_t size,
                           int maxW,
                           int maxH,
                           std::vector<uint8_t>& outRgba,
                           int& outW,
                           int& outH) {
    outRgba.clear();
    outW = 0;
    outH = 0;
    if (!data || size == 0 || size > 16 * 1024 * 1024 || maxW <= 0 || maxH <= 0) {
        return false;
    }

    int srcW = 0;
    int srcH = 0;
    int comp = 0;
    stbi_uc* pixels = nullptr;
    {
        // Borealis Switch builds define -DSTBI_NO_THREAD_LOCALS; serialize stb_image calls.
        std::lock_guard lock(stbiDecodeMutex());
        if (!stbi_info_from_memory(data, static_cast<int>(size), &srcW, &srcH, &comp)) {
            return false;
        }
        if (srcW <= 0 || srcH <= 0 || srcW > 4096 || srcH > 4096) {
            return false;
        }
        pixels = stbi_load_from_memory(data, static_cast<int>(size), &srcW, &srcH, &comp, 4);
    }
    if (!pixels) {
        return false;
    }

    if (srcW <= maxW && srcH <= maxH) {
        outW = srcW;
        outH = srcH;
        outRgba.resize(static_cast<size_t>(srcW) * static_cast<size_t>(srcH) * 4);
        std::memcpy(outRgba.data(), pixels, outRgba.size());
        {
            std::lock_guard lock(stbiDecodeMutex());
            stbi_image_free(pixels);
        }
        return true;
    }

    const double scaleX = static_cast<double>(maxW) / static_cast<double>(srcW);
    const double scaleY = static_cast<double>(maxH) / static_cast<double>(srcH);
    const double scale = std::min(scaleX, scaleY);
    const int dstW = std::max(1, static_cast<int>(std::lround(srcW * scale)));
    const int dstH = std::max(1, static_cast<int>(std::lround(srcH * scale)));

    outRgba.resize(static_cast<size_t>(dstW) * static_cast<size_t>(dstH) * 4);

    // 大比例缩小时用面积平均（box filter），避免双线性点采样丢失细节/产生摩尔纹；
    // 小比例缩小仍走双线性（更快也更平滑）。
    if (scale < 0.55) {
        const double stepX = static_cast<double>(srcW) / static_cast<double>(dstW);
        const double stepY = static_cast<double>(srcH) / static_cast<double>(dstH);
        for (int dy = 0; dy < dstH; ++dy) {
            const int sy0 = std::clamp(static_cast<int>(dy * stepY), 0, srcH - 1);
            const int sy1 = std::clamp(static_cast<int>(std::ceil((dy + 1) * stepY)), sy0 + 1, srcH);
            for (int dx = 0; dx < dstW; ++dx) {
                const int sx0 = std::clamp(static_cast<int>(dx * stepX), 0, srcW - 1);
                const int sx1 = std::clamp(static_cast<int>(std::ceil((dx + 1) * stepX)), sx0 + 1, srcW);

                uint32_t acc[4] = {0, 0, 0, 0};
                for (int sy = sy0; sy < sy1; ++sy) {
                    const uint8_t* row = pixels + (static_cast<size_t>(sy) * srcW + sx0) * 4;
                    for (int sx = sx0; sx < sx1; ++sx) {
                        for (int c = 0; c < 4; ++c) {
                            acc[c] += row[(sx - sx0) * 4 + c];
                        }
                    }
                }
                const uint32_t n =
                    static_cast<uint32_t>((sx1 - sx0) * (sy1 - sy0));
                uint8_t* dst = outRgba.data() + (static_cast<size_t>(dy) * dstW + dx) * 4;
                for (int c = 0; c < 4; ++c) {
                    dst[c] = static_cast<uint8_t>(acc[c] / (n > 0 ? n : 1));
                }
            }
        }

        {
            std::lock_guard lock(stbiDecodeMutex());
            stbi_image_free(pixels);
        }
        outW = dstW;
        outH = dstH;
        return true;
    }

    for (int dy = 0; dy < dstH; ++dy) {
        const double fy = dstH > 1
                              ? (static_cast<double>(dy) + 0.5) * static_cast<double>(srcH) /
                                        static_cast<double>(dstH) -
                                    0.5
                              : 0.0;
        const double cy = std::clamp(fy, 0.0, static_cast<double>(srcH - 1));
        const int y0 = static_cast<int>(std::floor(cy));
        const int y1 = std::min(y0 + 1, srcH - 1);
        const double wy = cy - static_cast<double>(y0);

        for (int dx = 0; dx < dstW; ++dx) {
            const double fx = dstW > 1
                                  ? (static_cast<double>(dx) + 0.5) * static_cast<double>(srcW) /
                                            static_cast<double>(dstW) -
                                        0.5
                                  : 0.0;
            const double cx = std::clamp(fx, 0.0, static_cast<double>(srcW - 1));
            const int x0 = static_cast<int>(std::floor(cx));
            const int x1 = std::min(x0 + 1, srcW - 1);
            const double wx = cx - static_cast<double>(x0);

            const uint8_t* p00 = pixels + (static_cast<size_t>(y0) * srcW + x0) * 4;
            const uint8_t* p10 = pixels + (static_cast<size_t>(y0) * srcW + x1) * 4;
            const uint8_t* p01 = pixels + (static_cast<size_t>(y1) * srcW + x0) * 4;
            const uint8_t* p11 = pixels + (static_cast<size_t>(y1) * srcW + x1) * 4;

            uint8_t* dst = outRgba.data() + (static_cast<size_t>(dy) * dstW + dx) * 4;
            for (int c = 0; c < 4; ++c) {
                const double topVal = p00[c] * (1.0 - wx) + p10[c] * wx;
                const double botVal = p01[c] * (1.0 - wx) + p11[c] * wx;
                const double val = topVal * (1.0 - wy) + botVal * wy;
                dst[c] = static_cast<uint8_t>(std::clamp(static_cast<int>(std::lround(val)), 0, 255));
            }
        }
    }

    {
        std::lock_guard lock(stbiDecodeMutex());
        stbi_image_free(pixels);
    }
    outW = dstW;
    outH = dstH;
    return true;
}

void applyRgbaTexture(brls::Image* img, const std::vector<uint8_t>& rgba, int w, int h) {
    if (!img || w <= 0 || h <= 0 ||
        rgba.size() != static_cast<size_t>(w) * static_cast<size_t>(h) * 4) {
        return;
    }
    NVGcontext* vg = brls::Application::getNVGContext();
    if (!vg) {
        return;
    }
    const int tex = nvgCreateImageRGBA(vg, w, h, 0, rgba.data());
    if (tex > 0) {
        img->innerSetImage(tex);
    }
}

/// 账号头像（userInfo.headImg）：下载后解码成不超过 128×128 的 RGBA，供顶栏胶囊与
/// 账号弹窗共用。头像很小（实测 132×133 的 JPEG 约 8 KB），跟着账号信息请求一起拉即可。
bool fetchAvatarRgba(const std::string& url,
                     const std::atomic<bool>* cancel,
                     std::vector<uint8_t>& outRgba,
                     int& outW,
                     int& outH) {
    if (url.empty()) {
        return false;
    }
    std::vector<uint8_t> bytes;
    std::string err;
    if (!api::Client::downloadBinary(url, bytes, &err, 4 * 1024 * 1024, cancel)) {
        return false;
    }
    if (bytes.size() <= 64) {
        return false;
    }
    return decodeDownscaleToRgba(bytes.data(), bytes.size(), 128, 128, outRgba, outW, outH);
}

/// 封面纹理的解码上限：按控件在屏上的**实际像素**算，而不是写死 320x180。
///
/// 卡片里的封面控件是 290x152（逻辑像素），Borealis 在底座 1080p 下用
/// `windowScale = 1.5` 把整个 UI 放大绘制，于是实际占 435x228 物理像素。
/// 竖版封面（云游戏封面基本是 3:4）在 contain-fit 下被"高度"卡住，旧代码
/// 320x180 只会解出约 135x180 的纹理，再被 FILL 拉到 435x228 上屏 —— 这就是糊的根因。
///
/// 现在按 宽度 = 控件物理宽度 × 1.1、高度给到 2.2 倍宽度（足够容纳竖版）来解码，
/// 纹理上屏时基本 1:1 或轻微降采样，清晰度直接吃满源图。
struct CoverTexBounds {
    int maxW = 320;
    int maxH = 180;
};

CoverTexBounds coverTextureBounds(float frameLogicalWidth) {
    float scale = brls::Application::windowScale;
    if (!(scale > 0.0f) || scale > 4.0f) {
        scale = 1.0f;
    }
    constexpr float kOversample = 1.1f; // 少量过采样，FILL 裁切 + 缩放后仍清晰
    CoverTexBounds b;
    b.maxW = static_cast<int>(std::lround(frameLogicalWidth * scale * kOversample));
    b.maxH = static_cast<int>(std::lround(frameLogicalWidth * scale * kOversample * 2.2f));
    b.maxW = std::clamp(b.maxW, 256, 768);
    b.maxH = std::clamp(b.maxH, 180, 1024);
    return b;
}

// 详情页封面的参考逻辑尺寸（大厅网格尺寸见 lobby_grid_layout.hpp）
constexpr float kDetailCoverWidth = 195.0f;
constexpr float kDetailCoverHeight = 264.0f;

/// 把 Borealis 的当前显示参数喂给纯逻辑布局函数（app/src/levelup/ui/lobby_grid_layout.hpp）。
/// 列数 / 卡宽 / 行数都不再写死断点：由「可用逻辑宽度 ÷ 期望卡宽」算列，
/// 再按物理像素兜底（高 DPI 平板不能只排 2 张巨卡），卡片宽度反算成正好铺满一行。
///
/// 桌面端（Windows / Linux / macOS）的 auto UI 缩放会把逻辑宽压在 ~1280，
/// 光看逻辑宽永远是 5 列 → 「大屏只是整体放大」。所以桌面传更紧的物理卡宽上限
/// （300px），让 1080p / 1440p / 4K 分别排 6 / 8 / 10 列；掌机与 Android 沿用 420px。
LobbyLayoutMetrics computeLobbyLayoutMetrics() {
    LobbyLayoutInput in;
    in.contentW = brls::Application::contentWidth;
    in.contentH = brls::Application::contentHeight;
    in.windowW = static_cast<float>(brls::Application::windowWidth);
    in.windowH = static_cast<float>(brls::Application::windowHeight);
    in.windowScale = brls::Application::windowScale;
#if defined(__SWITCH__) || defined(PLATFORM_ANDROID)
    in.maxCardPhysW = kLobbyMaxCardPhysW;
#else
    in.maxCardPhysW = kLobbyDesktopMaxCardPhysW;
#endif
    return levelup::ui::computeLobbyLayoutMetrics(in);
}

std::string formatNumberWithCommas(int value) {
    const bool neg = value < 0;
    uint64_t v = neg ? static_cast<uint64_t>(-static_cast<int64_t>(value))
                     : static_cast<uint64_t>(value);
    std::string raw = std::to_string(v);
    std::string out;
    out.reserve(raw.size() + raw.size() / 3 + 1);
    int count = 0;
    for (size_t i = raw.size(); i > 0; --i) {
        if (count > 0 && count % 3 == 0) {
            out.push_back(',');
        }
        out.push_back(raw[i - 1]);
        ++count;
    }
    if (neg) {
        out.push_back('-');
    }
    std::reverse(out.begin(), out.end());
    return out;
}

std::string formatPlayedDuration(int64_t seconds) {
    if (seconds <= 0) {
        return "暂无记录";
    }
    const int64_t totalMins = std::max<int64_t>(1, seconds / 60);
    const int64_t hours = totalMins / 60;
    const int64_t mins = totalMins % 60;
    if (hours <= 0) {
        return std::to_string(mins) + "分钟";
    }
    if (mins == 0) {
        return std::to_string(hours) + "小时";
    }
    return std::to_string(hours) + "小时" + std::to_string(mins) + "分钟";
}

std::string joinStrings(const std::vector<std::string>& items, const char* sep = "、") {
    std::string out;
    for (size_t i = 0; i < items.size(); ++i) {
        if (items[i].empty()) continue;
        if (!out.empty()) out += sep;
        out += items[i];
    }
    return out;
}

std::string stripHtmlToPlainText(std::string_view html) {
    if (html.empty()) return {};
    std::string raw;
    raw.reserve(html.size());

    auto startsWithCI = [](std::string_view s, std::string_view prefix) {
        if (s.size() < prefix.size()) return false;
        for (size_t i = 0; i < prefix.size(); ++i) {
            const char a = s[i];
            const char b = prefix[i];
            const char la = (a >= 'A' && a <= 'Z') ? static_cast<char>(a + 32) : a;
            const char lb = (b >= 'A' && b <= 'Z') ? static_cast<char>(b + 32) : b;
            if (la != lb) return false;
        }
        return true;
    };

    size_t i = 0;
    while (i < html.size()) {
        if (html[i] == '<') {
            const size_t close = html.find('>', i + 1);
            if (close == std::string_view::npos) {
                break;
            }
            const std::string_view tag = html.substr(i + 1, close - i - 1);
            if (startsWithCI(tag, "br") || startsWithCI(tag, "/p") ||
                startsWithCI(tag, "/div") || startsWithCI(tag, "/li") ||
                startsWithCI(tag, "/tr") || startsWithCI(tag, "/h")) {
                raw.push_back('\n');
            } else if (startsWithCI(tag, "li")) {
                raw += "• ";
            }
            i = close + 1;
            continue;
        }
        if (html[i] == '&') {
            const std::string_view rem = html.substr(i);
            if (startsWithCI(rem, "&nbsp;")) {
                raw.push_back(' ');
                i += 6;
                continue;
            }
            if (startsWithCI(rem, "&lt;")) {
                raw.push_back('<');
                i += 4;
                continue;
            }
            if (startsWithCI(rem, "&gt;")) {
                raw.push_back('>');
                i += 4;
                continue;
            }
            if (startsWithCI(rem, "&amp;")) {
                raw.push_back('&');
                i += 5;
                continue;
            }
            if (startsWithCI(rem, "&quot;")) {
                raw.push_back('"');
                i += 6;
                continue;
            }
            if (startsWithCI(rem, "&#39;") || startsWithCI(rem, "&apos;")) {
                raw.push_back('\'');
                i += (rem[1] == '#') ? 5 : 6;
                continue;
            }
        }
        if (html[i] != '\r') {
            raw.push_back(html[i]);
        }
        ++i;
    }

    // Trim whitespace per line and collapse blank lines
    std::string out;
    out.reserve(raw.size());
    size_t pos = 0;
    while (pos <= raw.size()) {
        const size_t nl = raw.find('\n', pos);
        const size_t end = (nl == std::string::npos) ? raw.size() : nl;
        size_t l = pos;
        while (l < end && (raw[l] == ' ' || raw[l] == '\t')) ++l;
        size_t r = end;
        while (r > l && (raw[r - 1] == ' ' || raw[r - 1] == '\t')) --r;
        if (r > l) {
            if (!out.empty()) out.push_back('\n');
            out.append(raw, l, r - l);
        }
        if (nl == std::string::npos) break;
        pos = nl + 1;
    }
    return out;
}

std::string formatPowerRateSummary(const api::PowerProductsInfo& info) {
    const std::string p = stripHtmlToPlainText(info.periodDesc);
    const std::string c = stripHtmlToPlainText(info.consumeDesc);
    if (!p.empty() && !c.empty()) {
        return p + "\n" + c;
    }
    return !p.empty() ? p : c;
}

std::string truncateUtf8(const std::string& s, size_t maxBytes) {
    if (s.size() <= maxBytes) {
        return s;
    }
    size_t end = maxBytes > 3 ? maxBytes - 3 : maxBytes;
    while (end > 0 && (static_cast<unsigned char>(s[end]) & 0xC0U) == 0x80U) {
        --end;
    }
    return s.substr(0, end) + "...";
}

std::string joinGameCategories(const std::vector<std::string>& cats) {
    if (cats.empty()) {
        return "云游戏";
    }
    std::string out;
    const size_t limit = std::min<size_t>(cats.size(), 2);
    for (size_t i = 0; i < limit; ++i) {
        if (i > 0) {
            out += " · ";
        }
        out += cats[i];
    }
    return out;
}

std::string detectDisplayBadge(int handheldResolution) {
    const int hhRes = normalizeHandheldResolution(handheldResolution);
#ifdef __SWITCH__
    if (appletGetOperationMode() == AppletOperationMode_Console) {
        return "底座 1080p60";
    }
    return hhRes == AppConfig::kHandheldRes1080 ? "掌机 1080p60" : "掌机 720p60";
#else
    if (hhRes == AppConfig::kHandheldResAuto) {
        const auto [w, h] = resolveTargetResolution(false,
                                                  hhRes,
                                                  brls::Application::windowWidth,
                                                  brls::Application::windowHeight);
        return "自动 " + std::to_string(w) + "×" + std::to_string(h) + "60";
    }
    return hhRes == AppConfig::kHandheldRes1080 ? "1080p60" : "720p60";
#endif
}

int percentToFiveStepIndex(int pct) {
    static const int kSteps[5] = {0, 25, 50, 75, 100};
    int bestIdx = 4;
    int bestDiff = 9999;
    for (int i = 0; i < 5; ++i) {
        const int diff = std::abs(pct - kSteps[i]);
        if (diff < bestDiff) {
            bestDiff = diff;
            bestIdx = i;
        }
    }
    return bestIdx;
}

int fiveStepIndexToPercent(int idx) {
    static const int kSteps[5] = {0, 25, 50, 75, 100};
    return kSteps[std::clamp(idx, 0, 4)];
}

} // namespace

LevelUpLobbyActivity::LevelUpLobbyActivity() = default;

LevelUpLobbyActivity::~LevelUpLobbyActivity() {
    m_alive->store(false);
    m_lobbyCancel.store(true);
    m_qrCancel.store(true);
    m_updateCancel.store(true);
    if (m_prewarmCancel) {
        m_prewarmCancel->store(true);
    }
    if (m_windowSizeSubValid) {
        brls::Application::getWindowSizeChangedEvent()->unsubscribe(m_windowSizeSub);
        m_windowSizeSubValid = false;
    }
    if (m_windowFocusSubValid) {
        brls::Application::getWindowFocusChangedEvent()->unsubscribe(m_windowFocusSub);
        m_windowFocusSubValid = false;
    }
    if (m_runLoopSubValid) {
        brls::Application::getRunLoopEvent()->unsubscribe(m_runLoopSub);
        m_runLoopSubValid = false;
    }
    stopCoverWorker();
    if (m_qrThread.joinable()) {
        m_qrThread.join();
    }
    if (m_updateCheckThread.joinable()) {
        m_updateCheckThread.join();
    }
    if (m_updateDownloadThread.joinable()) {
        m_updateDownloadThread.join();
    }
    if (m_netThread.joinable()) {
        m_netThread.join();
    }
    if (m_userInfoThread.joinable()) {
        m_userInfoThread.join();
    }
    if (m_favThread.joinable()) {
        m_favThread.join();
    }
    if (m_detailThread.joinable()) {
        m_detailThread.join();
    }
    if (m_historyThread.joinable()) {
        m_historyThread.join();
    }
    if (m_prewarmThread.joinable()) {
        m_prewarmThread.join();
    }
}

brls::View* LevelUpLobbyActivity::createContentView() {
    m_store.ensureDirectories();
    m_cfg = m_store.loadConfig();
    levelup::feedback::applyConfig(
        m_cfg.uiSoundEnabled, m_cfg.uiHapticEnabled, m_cfg.rumbleEnabled, m_cfg.rumbleStrength);
#ifdef __SWITCH__
    applySwapInputKeysNow(isUiXboxAbxy(m_cfg.abxyLayoutMode));
#else
    applySwapInputKeysNow(m_cfg.abxyLayoutMode == AppConfig::kAbxyBothXbox);
    brls::Application::setUiScalePercent(m_cfg.uiScalePercent);
#endif
    if (m_cfg.deviceId.empty()) {
        m_cfg.deviceId = randomHex32();
        m_store.saveConfig(m_cfg);
    }
    m_library = m_store.loadLibrary();
    m_recent = m_store.loadRecent(m_cfg.cred.userId);
    m_favorites = m_store.loadFavorites(m_cfg.cred.userId);

    m_isDarkTheme = syncSystemDarkTheme();
    const LobbyPalette& pal = currentLobbyPalette(m_isDarkTheme);

    m_root = new AmbientRootBox(brls::Axis::COLUMN);
    m_root->setAmbientColors(
        pal.pageBg,
        m_isDarkTheme ? nvgRGBA(10, 132, 255, 24) : nvgRGBA(0, 122, 255, 16));
    m_root->setJustifyContent(brls::JustifyContent::FLEX_START);
    m_root->setAlignItems(brls::AlignItems::STRETCH);

#ifdef __SWITCH__
    const AppletType appletType = appletGetAppletType();
    if (appletType != AppletType_Application && appletType != AppletType_SystemApplication) {
        auto* banner = new brls::Box(brls::Axis::ROW);
        banner->setBackgroundColor(pal.bannerWarnBg);
        banner->setPadding(6.0f, 24.0f, 6.0f, 24.0f);
        banner->setJustifyContent(brls::JustifyContent::CENTER);

        auto* warn = new brls::Label();
        warn->setText(
            "警告：当前为相册模式(低内存，硬解易崩溃)。请退回桌面按住 R 打开任意游戏以满血模式启动！");
        warn->setFontSize(14.5f);
        warn->setTextColor(nvgRGB(255, 255, 255));
        banner->addView(warn);
        m_root->addView(banner);
    }
#endif

    // 顶部导航栏：官方圆角图标 + 品牌标题 + 模式角标 + 胶囊搜索框 + 账号胶囊 + 菜单按钮
    m_header = new brls::Box(brls::Axis::ROW);
    m_header->setHeight(kLobbyHeaderH);
    m_header->setPadding(0.0f, 24.0f, 0.0f, 24.0f);
    m_header->setJustifyContent(brls::JustifyContent::SPACE_BETWEEN);
    m_header->setAlignItems(brls::AlignItems::CENTER);

    auto* leftGroup = new brls::Box(brls::Axis::ROW);
    leftGroup->setAlignItems(brls::AlignItems::CENTER);

    m_brandIcon = new brls::Image();
    m_brandIcon->setDimensions(36.0f, 36.0f);
    m_brandIcon->setScalingType(brls::ImageScalingType::FIT);
    m_brandIcon->setImageFromRes("img/levelup_96.png");
    m_brandIcon->setMarginRight(10.0f);
    leftGroup->addView(m_brandIcon);

    m_brandLabel = new brls::Label();
#ifdef __SWITCH__
    m_brandLabel->setText("LevelUp-NX");
#else
    m_brandLabel->setText("LevelUP");
#endif
    m_brandLabel->setFontSize(23.0f);
    m_brandLabel->setMarginRight(10.0f);
    leftGroup->addView(m_brandLabel);

    m_modeBadgeBox = new StyledSurfaceBox(brls::Axis::ROW);
    m_modeBadgeBox->setHeight(28.0f);
    m_modeBadgeBox->setPadding(0.0f, 11.0f, 0.0f, 11.0f);
    m_modeBadgeBox->setAlignItems(brls::AlignItems::CENTER);
    m_modeBadgeBox->setSurfaceRadius(14.0f);
    m_modeBadgeBox->setSurfaceBorderWidth(0.0f);
    m_modeBadgeBox->setMarginRight(12.0f);

    m_modeBadge = new brls::Label();
    m_modeBadge->setText(detectDisplayBadge(m_cfg.handheldResolution));
    m_modeBadge->setFontSize(13.5f);
    m_modeBadgeBox->addView(m_modeBadge);
    leftGroup->addView(m_modeBadgeBox);

    m_updateBadgeBox = new StyledSurfaceBox(brls::Axis::ROW);
    m_updateBadgeBox->setHeight(30.0f);
    m_updateBadgeBox->setPadding(0.0f, 11.0f, 0.0f, 11.0f);
    m_updateBadgeBox->setAlignItems(brls::AlignItems::CENTER);
    m_updateBadgeBox->setSurfaceRadius(15.0f);
    m_updateBadgeBox->setSurfaceBorderWidth(1.0f);
    m_updateBadgeBox->setHideHighlight(true);
    m_updateBadgeBox->setFocusElevation(true, 0.0f, 1.0f, 1.5f, nvgRGBA(0, 0, 0, 0));
    m_updateBadgeBox->setMarginRight(10.0f);
    m_updateBadgeBox->setFocusable(true);
    m_updateBadgeBox->setVisibility(brls::Visibility::GONE);
    m_updateBadgeBox->registerClickAction([this](brls::View*) {
        if (m_gizletAvailableUpdate.has_value()) {
            openGizletUpdateModal(*m_gizletAvailableUpdate);
        } else if (m_availableUpdate.has_value()) {
            openUpdateModal(*m_availableUpdate);
        } else {
            checkForUpdatesAsync(true);
        }
        return true;
    });
    m_updateBadgeBox->addGestureRecognizer(new brls::TapGestureRecognizer(m_updateBadgeBox));

    m_updateBadgeIcon = new VectorIconView(VectorIconKind::Download, 15.0f, pal.accent);
    m_updateBadgeIcon->setMarginRight(5.0f);
    m_updateBadgeBox->addView(m_updateBadgeIcon);

    m_updateBadgeLabel = new brls::Label();
    m_updateBadgeLabel->setText("发现新版本");
    m_updateBadgeLabel->setFontSize(13.5f);
    m_updateBadgeLabel->setSingleLine(true);
    m_updateBadgeBox->addView(m_updateBadgeLabel);
    leftGroup->addView(m_updateBadgeBox);

    m_searchBox = new StyledSurfaceBox(brls::Axis::ROW);
    m_searchBox->setHeight(42.0f);
    m_searchBox->setMinWidth(168.0f);
    m_searchBox->setMaxWidth(260.0f);
    m_searchBox->setPadding(0.0f, 16.0f, 0.0f, 16.0f);
    m_searchBox->setSurfaceRadius(21.0f);
    m_searchBox->setSurfaceBorderWidth(1.0f);
    m_searchBox->setHideHighlight(true);
    m_searchBox->setFocusElevation(true, 0.0f, 1.0f, 1.5f, nvgRGBA(0, 0, 0, 0));
    m_searchBox->setAlignItems(brls::AlignItems::CENTER);
    m_searchBox->setFocusable(true);
    m_searchBox->registerClickAction([this](brls::View*) {
        openSearchIme();
        return true;
    });
    m_searchBox->addGestureRecognizer(new brls::TapGestureRecognizer(m_searchBox));

    m_searchIcon = new VectorIconView(VectorIconKind::Search, 16.0f, pal.inkTertiary);
    m_searchIcon->setMarginRight(8.0f);
    m_searchBox->addView(m_searchIcon);

    m_searchChip = new brls::Label();
    m_searchChip->setFontSize(14.5f);
    m_searchChip->setSingleLine(true);
    m_searchChip->setText("搜索游戏 (Y)");
    m_searchBox->addView(m_searchChip);
    leftGroup->addView(m_searchBox);

    m_header->addView(leftGroup);

    auto* rightGroup = new brls::Box(brls::Axis::ROW);
    rightGroup->setAlignItems(brls::AlignItems::CENTER);

    m_accountBox = new StyledSurfaceBox(brls::Axis::ROW);
    m_accountBox->setHeight(42.0f);
    m_accountBox->setPadding(0.0f, 16.0f, 0.0f, 16.0f);
    m_accountBox->setSurfaceRadius(21.0f);
    m_accountBox->setSurfaceBorderWidth(1.0f);
    m_accountBox->setHideHighlight(true);
    m_accountBox->setFocusElevation(true, 0.0f, 1.0f, 1.5f, nvgRGBA(0, 0, 0, 0));
    m_accountBox->setAlignItems(brls::AlignItems::CENTER);
    m_accountBox->setMarginRight(10.0f);
    m_accountBox->setFocusable(true);
    m_accountBox->registerClickAction([this](brls::View*) {
        if (m_cfg.cred.sessionKey.empty()) {
            openQrLoginModal();
        } else {
            openAccountModal();
        }
        return true;
    });
    m_accountBox->addGestureRecognizer(new brls::TapGestureRecognizer(m_accountBox));

    // 真实头像（登录后从 userInfo.headImg 拉取），未登录 / 未加载 / 加载失败时退回小人图标
    m_accountAvatar = new brls::Image();
    m_accountAvatar->setDimensions(26.0f, 26.0f);
    m_accountAvatar->setScalingType(brls::ImageScalingType::FILL);
    m_accountAvatar->setCornerRadius(13.0f);
    m_accountAvatar->setMarginRight(7.0f);
    m_accountAvatar->setVisibility(brls::Visibility::GONE);
    m_accountBox->addView(m_accountAvatar);
    if (m_avatarReady && !m_avatarRgba.empty() && m_avatarTexW > 0 && m_avatarTexH > 0) {
        applyRgbaTexture(m_accountAvatar, m_avatarRgba, m_avatarTexW, m_avatarTexH);
    }

    m_accountIcon = new VectorIconView(VectorIconKind::Key, 18.0f, pal.accountGuestIcon);
    m_accountIcon->setMarginRight(7.0f);
    m_accountBox->addView(m_accountIcon);

    m_accountLabel = new brls::Label();
    m_accountLabel->setFontSize(14.5f);
    m_accountLabel->setSingleLine(true);
    m_accountLabel->setMaxWidth(360.0f);
    m_accountBox->addView(m_accountLabel);
    rightGroup->addView(m_accountBox);

    m_menuBox = new StyledSurfaceBox(brls::Axis::ROW);
    m_menuBox->setHeight(42.0f);
    m_menuBox->setPadding(0.0f, 17.0f, 0.0f, 17.0f);
    m_menuBox->setSurfaceRadius(21.0f);
    m_menuBox->setSurfaceBorderWidth(1.0f);
    m_menuBox->setHideHighlight(true);
    m_menuBox->setFocusElevation(true, 0.0f, 1.0f, 1.5f, nvgRGBA(0, 0, 0, 0));
    m_menuBox->setAlignItems(brls::AlignItems::CENTER);
    m_menuBox->setFocusable(true);
    m_menuBox->registerClickAction([this](brls::View*) {
        openQuickMenuModal();
        return true;
    });
    m_menuBox->addGestureRecognizer(new brls::TapGestureRecognizer(m_menuBox));

    m_menuIcon = new VectorIconView(VectorIconKind::Menu, 18.0f, pal.inkPrimary);
    m_menuIcon->setMarginRight(8.0f);
    m_menuBox->addView(m_menuIcon);

    m_menuLabel = new brls::Label();
    m_menuLabel->setText("菜单");
    m_menuLabel->setFontSize(15.0f);
    m_menuBox->addView(m_menuLabel);
    rightGroup->addView(m_menuBox);

    m_header->addView(rightGroup);
    m_root->addView(m_header);

    // 分类药丸栏（支持窄屏横向滚动）
    m_categoryBar = new brls::Box(brls::Axis::ROW);
    m_categoryBar->setHeight(kLobbyCategoryH);
    m_categoryBar->setPadding(0.0f, 24.0f, 0.0f, 24.0f);
    m_categoryBar->setAlignItems(brls::AlignItems::CENTER);
    m_categoryBar->setLineBottom(1.0f);

    m_categoryScroll = new brls::HScrollingFrame();
    m_categoryScroll->setGrow(1.0f);
    m_categoryScroll->setHeight(kLobbyCategoryH);
    m_categoryScroll->setScrollingBehavior(brls::ScrollingBehavior::CENTERED);
    m_categoryScroll->setScrollingIndicatorVisible(false);

    m_categoryStrip = new brls::Box(brls::Axis::ROW);
    m_categoryStrip->setWidth(brls::View::AUTO);
    m_categoryStrip->setHeight(kLobbyCategoryH);
    m_categoryStrip->setPadding(12.0f, 0.0f, 12.0f, 0.0f);
    m_categoryStrip->setAlignItems(brls::AlignItems::CENTER);

    m_categoryScroll->setContentView(m_categoryStrip);
    m_categoryBar->addView(m_categoryScroll);
    m_root->addView(m_categoryBar);

    // 游戏网格滚动区
    m_scrollFrame = new AppleScrollingFrame(m_isDarkTheme);
    m_scrollFrame->setGrow(1.0f);
    m_scrollFrame->setScrollingBehavior(brls::ScrollingBehavior::CENTERED);
    m_root->addView(m_scrollFrame);

    // 底栏按键提示、居中署名信息 & 游戏计数
    m_footer = new brls::Box(brls::Axis::ROW);
    m_footer->setHeight(kLobbyFooterH);
    m_footer->setPadding(0.0f, 24.0f, 0.0f, 24.0f);
    m_footer->setJustifyContent(brls::JustifyContent::SPACE_BETWEEN);
    m_footer->setAlignItems(brls::AlignItems::CENTER);
    m_footer->setLineTop(1.0f);

    m_hintRow = new brls::Box(brls::Axis::ROW);
    m_hintRow->setAlignItems(brls::AlignItems::CENTER);
    m_footerKeycaps.clear();
    m_footerKeycapTexts.clear();
    m_footerActionTexts.clear();
    m_accountHintLabel = nullptr;

    auto addFooterHint = [&](const char* keyText, const char* actionText, bool isAccountHint = false) {
        auto* cap = new StyledSurfaceBox(brls::Axis::ROW);
        cap->setHeight(kLobbyKeycapH);
        cap->setMinWidth(kLobbyKeycapMinW);
        cap->setPadding(0.0f, 7.0f, 0.0f, 7.0f);
        cap->setMarginRight(6.0f);
        cap->setAlignItems(brls::AlignItems::CENTER);
        cap->setJustifyContent(brls::JustifyContent::CENTER);
        cap->setSurfaceRadius(7.0f);
        cap->setSurfaceBorderWidth(1.0f);
        cap->setSurfaceColors(pal.surfacePill, pal.hairline);

        auto* capLbl = new brls::Label();
        capLbl->setText(keyText);
        capLbl->setFontSize(kLobbyKeycapFont);
        capLbl->setSingleLine(true);
        capLbl->setTextColor(pal.inkSecondary);
        cap->addView(capLbl);
        m_hintRow->addView(cap);

        auto* actLbl = new brls::Label();
        actLbl->setText(actionText);
        actLbl->setFontSize(kLobbyHintFont);
        actLbl->setSingleLine(true);
        actLbl->setTextColor(pal.inkTertiary);
        actLbl->setMarginRight(14.0f);
        m_hintRow->addView(actLbl);

        m_footerKeycaps.push_back(cap);
        m_footerKeycapTexts.push_back(capLbl);
        m_footerActionTexts.push_back(actLbl);
        if (isAccountHint) {
            m_accountHintLabel = actLbl;
        }
    };

#ifdef __SWITCH__
    addFooterHint("A", "详情");
    addFooterHint("Y", "搜索");
    addFooterHint("X", "登录", true);
    addFooterHint("ZL/ZR", "翻页");
    addFooterHint("+", "设置");
    addFooterHint("-", "刷新");
#else
    addFooterHint("A / Enter", "详情");
    addFooterHint("Y / 点搜索", "搜索");
    addFooterHint("X / 点账号", "登录", true);
    addFooterHint("LT / RT", "翻页");
    addFooterHint("Start / 菜单", "快捷菜单");
    addFooterHint("Select", "刷新");
#endif
    m_footer->addView(m_hintRow);

    m_creditBar = new StyledSurfaceBox(brls::Axis::ROW);
    m_creditBar->setHeight(32.0f);
    m_creditBar->setPadding(0.0f, 12.0f, 0.0f, 12.0f);
    m_creditBar->setAlignItems(brls::AlignItems::CENTER);
    m_creditBar->setJustifyContent(brls::JustifyContent::CENTER);
    m_creditBar->setSurfaceRadius(10.0f);
    m_creditBar->setSurfaceColors(nvgRGBA(0, 0, 0, 0), nvgRGBA(0, 0, 0, 0), pal.cardBorderFocused);
    m_creditBar->setFocusBackgroundColor(pal.surfacePill);
    m_creditBar->setSurfaceBorderWidth(1.0f);
    m_creditBar->setFocusable(true);
    m_creditBar->setHideHighlight(true);
    m_creditBar->setFocusElevation(true, 0.0f, 1.0f, 1.25f, nvgRGBA(0, 0, 0, 0));

    auto* biliBadge = new brls::Box(brls::Axis::ROW);
    biliBadge->setPadding(2.0f, 8.0f, 2.0f, 8.0f);
    biliBadge->setCornerRadius(6.0f);
    biliBadge->setBackgroundColor(pal.biliPink);
    biliBadge->setMarginRight(8.0f);
    auto* biliBadgeLabel = new brls::Label();
    biliBadgeLabel->setText("bilibili");
    biliBadgeLabel->setFontSize(12.5f);
    biliBadgeLabel->setTextColor(nvgRGB(255, 255, 255));
    biliBadge->addView(biliBadgeLabel);
    m_creditBar->addView(biliBadge);

    m_creditPrefix = new brls::Label();
    m_creditPrefix->setText("UP主 ");
    m_creditPrefix->setFontSize(13.5f);
    m_creditPrefix->setSingleLine(true);
    m_creditBar->addView(m_creditPrefix);

    m_creditName = new brls::Label();
    m_creditName->setText("牛巨眼");
    m_creditName->setFontSize(14.5f);
    m_creditName->setSingleLine(true);
    m_creditBar->addView(m_creditName);

    m_creditSuffix = new brls::Label();
    m_creditSuffix->setText(" · QQ群 1103495881");
    m_creditSuffix->setFontSize(13.0f);
    m_creditSuffix->setSingleLine(true);
    m_creditBar->addView(m_creditSuffix);

    m_creditBar->registerClickAction([this](brls::View*) {
        const auto now = std::chrono::steady_clock::now();
        if (m_lastCreditTap.time_since_epoch().count() != 0 &&
            std::chrono::duration_cast<std::chrono::milliseconds>(now - m_lastCreditTap).count() > 2500) {
            m_creditTapCount = 0;
        }
        m_lastCreditTap = now;
        if (++m_creditTapCount >= 20) {
            m_qMenuUnlocked = true;
        }
        brls::Application::notify("B站：牛巨眼 · 官方QQ群：1103495881");
        return true;
    });
    m_creditBar->addGestureRecognizer(new brls::TapGestureRecognizer(m_creditBar));
    m_footer->addView(m_creditBar);

    m_countLabel = new brls::Label();
    m_countLabel->setFontSize(14.0f);
    m_countLabel->setSingleLine(true);
    m_footer->addView(m_countLabel);

    m_root->addView(m_footer);

    // Global Lobby Controller Actions
    m_root->registerAction(
        "搜索",
        brls::BUTTON_Y,
        [this](brls::View*) {
            openSearchIme();
            return true;
        },
        true,
        false,
        brls::SOUND_CLICK);

    m_root->registerAction(
        "账号/登录",
        brls::BUTTON_X,
        [this](brls::View*) {
            if (m_cfg.cred.sessionKey.empty()) {
                openQrLoginModal();
            } else {
                openAccountModal();
            }
            return true;
        },
        true,
        false,
        brls::SOUND_CLICK);

    m_root->registerAction(
        "上一分类",
        brls::BUTTON_LB,
        [this](brls::View*) {
            cycleCategory(-1);
            return true;
        },
        true,
        false,
        brls::SOUND_FOCUS_SIDEBAR);

    m_root->registerAction(
        "下一分类",
        brls::BUTTON_RB,
        [this](brls::View*) {
            cycleCategory(1);
            return true;
        },
        true,
        false,
        brls::SOUND_FOCUS_SIDEBAR);

    m_root->registerAction(
        "上一页",
        brls::BUTTON_LT,
        [this](brls::View*) {
            changePage(-1);
            return true;
        },
        true,
        false,
        brls::SOUND_NONE);

    m_root->registerAction(
        "下一页",
        brls::BUTTON_RT,
        [this](brls::View*) {
            changePage(1);
            return true;
        },
        true,
        false,
        brls::SOUND_NONE);

    m_root->registerAction(
        "菜单",
        brls::BUTTON_START,
        [this](brls::View*) {
            openQuickMenuModal();
            return true;
        },
        true,
        false,
        brls::SOUND_CLICK);

    m_root->registerAction(
        "刷新/清搜",
        brls::BUTTON_BACK,
        [this](brls::View*) {
            if (!m_searchQuery.empty()) {
                m_searchQuery.clear();
                m_currentPage = 0;
                updateHeaderUi();
                rebuildCategoryStrip();
                rebuildGameGrid();
            } else {
                refreshOnlineDataAsync(true);
            }
            return true;
        },
        true,
        false,
        brls::SOUND_CLICK);

    // 掌机/底座切换后按新的实际像素重解码封面（Activity::onWindowSizeChanged 非虚函数）
    m_windowSizeSub = brls::Application::getWindowSizeChangedEvent()->subscribe([this]() {
        handleDisplayScaleChanged();
    });
    m_windowSizeSubValid = true;

    std::shared_ptr<std::atomic<bool>> alive = m_alive;
    m_windowFocusSub = brls::Application::getWindowFocusChangedEvent()->subscribe(
        [this, alive](bool focused) {
            if (!focused) {
                return;
            }
            brls::sync([this, alive]() {
                if (!alive->load()) {
                    return;
                }
                syncThemeFromSystem(false);
            });
            // 兜底：部分系统固件下从 HOME 切回时 set:sys 状态可能略晚于 OnFocusState 更新
            brls::delay(250, [this, alive]() {
                if (!alive->load()) {
                    return;
                }
                syncThemeFromSystem(false);
            });
        });
    m_windowFocusSubValid = true;

    // 兜底轮询：在 SuspendHomeSleep 或部分引导环境下，从系统设置切回前台时
    // OnFocusState 事件可能未触发或被合并；仅在前台大厅时每 500ms 检查一次系统主题。
    m_lastThemePollTime = std::chrono::steady_clock::now();
    m_seenResumeEpoch = resumeEpoch();
    m_lastPollWallMs = unixMillisNow();
    m_lastPollSteadyMs = steadyMillisNow();
    m_runLoopSub = brls::Application::getRunLoopEvent()->subscribe([this, alive]() {
        if (!alive->load()) {
            return;
        }
        if (isForegroundActivity()) {
            flushReadyCovers(2);
            // 标签栏重建 / 换分辨率后要等一帧布局才知道药丸的真实宽度，所以放到这里做。
            if (m_categoryScrollPending) {
                scrollCategoryStripToSelected(false);
            }
        }
        if (!isForegroundActivity()) {
            return;
        }
        const auto now = std::chrono::steady_clock::now();
        if (now - m_lastThemePollTime < std::chrono::milliseconds(500)) {
            return;
        }
        m_lastThemePollTime = now;

        const int64_t nowWallMs = unixMillisNow();
        const int64_t nowSteadyMs = steadyMillisNow();
        const uint64_t curResumeEpoch = resumeEpoch();
        bool wokeNow = (curResumeEpoch != m_seenResumeEpoch);
        if (m_lastPollWallMs > 0 && m_lastPollSteadyMs > 0 &&
            nowWallMs > m_lastPollWallMs && nowSteadyMs >= m_lastPollSteadyMs) {
            const int64_t wallDelta = nowWallMs - m_lastPollWallMs;
            const int64_t steadyDelta = nowSteadyMs - m_lastPollSteadyMs;
            if ((wallDelta - steadyDelta) >= 15000) {
                if (!wokeNow) {
                    recordSystemResume(nowSteadyMs);
                }
                wokeNow = true;
            }
        }
        m_lastPollWallMs = nowWallMs;
        m_lastPollSteadyMs = nowSteadyMs;

        if (wokeNow) {
            m_seenResumeEpoch = resumeEpoch();
            m_nextUserInfoRefreshAllowed = now + std::chrono::seconds(4);
            logInfo("[Lobby] system wake detected (epoch=" + std::to_string(m_seenResumeEpoch) +
                    "), deferring background poll 4s");
            input::zeroAllVibrationDevices("lobby-wake");
        }

        syncThemeFromSystem(false);
        if (!m_cfg.cred.sessionKey.empty() &&
            now >= m_nextUserInfoRefreshAllowed &&
            (m_lastUserInfoRefresh.time_since_epoch().count() == 0 ||
             now - m_lastUserInfoRefresh >= std::chrono::seconds(60)) &&
            isNetworkReady()) {
            refreshUserInfoAsync();
        }
    });
    m_runLoopSubValid = true;

    applyChromeTheme();
    applyResponsiveLayout();
    return m_root;
}

void LevelUpLobbyActivity::onContentAvailable() {
    startCoverWorker();
    updateHeaderUi();
    rebuildCategoryStrip();
    rebuildGameGrid();

    if (!m_cfg.cred.sessionKey.empty()) {
        refreshOnlineDataAsync(false);
    }
#ifdef __SWITCH__
    if (m_cfg.autoCheckUpdate) {
        checkForUpdatesAsync(false);
    }
#endif
    startDialPrewarm();

    if (const char* autoLaunch = std::getenv("LEVELUP_AUTO_LAUNCH");
        autoLaunch && autoLaunch[0] != '\0' && !m_cfg.cred.sessionKey.empty() &&
        !m_library.games.empty()) {
        const std::string target(autoLaunch);
        const GameEntry* found = &m_library.games.front();
        if (target != "first" && target != "1") {
            for (const auto& g : m_library.games) {
                if (g.gameId == target || g.name == target) {
                    found = &g;
                    break;
                }
            }
        }
        GameEntry chosen = *found;
        brls::sync([this, chosen]() {
            logInfo("[Lobby] auto-launching game: " + chosen.name + " (" + chosen.gameId + ")");
            launchGame(chosen);
        });
    }
}

// 大厅预热测速：此时既没有云实例、也没有 flow，探测只打各区域的测速网关，
// 不消耗云游戏时长；结果落盘后，下一次点「启动」时 apply 就能带上新鲜的全区域延迟表。
void LevelUpLobbyActivity::startDialPrewarm() {
    if (m_prewarmStarted.exchange(true)) {
        return;
    }
    if (m_cfg.lpUuid.empty() || m_cfg.lastPkgName <= 0) {
        logInfo("[Lobby] dial prewarm skipped (need one streaming session first)");
        return;
    }
    m_prewarmCancel = std::make_shared<std::atomic<bool>>(false);
    auto cancel = m_prewarmCancel;
    const std::string lpUuid = m_cfg.lpUuid;
    const int64_t pkg = m_cfg.lastPkgName;
    logInfo("[Lobby] dial prewarm start uuid=" + lpUuid + " pkg=" + std::to_string(pkg));
    if (m_prewarmThread.joinable()) {
        m_prewarmThread.join();
    }
    m_prewarmThread = std::thread([lpUuid, pkg, cancel]() {
        ytcx::dialPrewarm(lpUuid, pkg, ytcx::kDialCachePath, cancel.get());
    });
}

void LevelUpLobbyActivity::syncThemeFromSystem(bool forceRebuild) {
    const bool dark = syncSystemDarkTheme();
    if (dark == m_isDarkTheme && !forceRebuild) {
        return;
    }
    m_isDarkTheme = dark;
    applyChromeTheme();
    updateHeaderUi();
    if (isForegroundActivity()) {
        rebuildCategoryStrip();
        rebuildGameGrid();
    } else {
        m_needsGridRebuild = true;
    }
}

void LevelUpLobbyActivity::applyChromeTheme() {
    const LobbyPalette& pal = currentLobbyPalette(m_isDarkTheme);
    if (m_root) {
        m_root->setAmbientColors(
            pal.pageBg,
            m_isDarkTheme ? nvgRGBA(10, 132, 255, 24) : nvgRGBA(0, 122, 255, 16));
    }
    if (m_creditBar) {
        m_creditBar->setSurfaceColors(
            nvgRGBA(0, 0, 0, 0), nvgRGBA(0, 0, 0, 0), pal.cardBorderFocused);
        m_creditBar->setFocusBackgroundColor(pal.surfacePill);
        m_creditBar->setFocusElevation(true, 0.0f, 1.0f, 1.25f, nvgRGBA(0, 0, 0, 0));
    }
    if (m_creditPrefix) {
        m_creditPrefix->setTextColor(pal.inkSecondary);
    }
    if (m_creditName) {
        m_creditName->setTextColor(pal.biliPink);
    }
    if (m_creditSuffix) {
        m_creditSuffix->setTextColor(pal.inkTertiary);
    }
    if (m_header) {
        m_header->setBackgroundColor(pal.headerBg);
    }
    if (m_brandLabel) {
        m_brandLabel->setTextColor(pal.inkPrimary);
    }
    if (m_modeBadgeBox) {
        m_modeBadgeBox->setSurfaceColors(pal.modeBadgeBg, nvgRGBA(0, 0, 0, 0));
    }
    if (m_modeBadge) {
        m_modeBadge->setTextColor(pal.modeBadgeText);
    }
    if (m_updateBadgeBox) {
        m_updateBadgeBox->setSurfaceColors(
            pal.accentSoftBg, pal.cardBorderFocused, pal.accent);
        m_updateBadgeBox->setFocusElevation(true, 0.0f, 1.0f, 1.5f, nvgRGBA(0, 0, 0, 0));
    }
    if (m_searchBox) {
        m_searchBox->setFocusElevation(true, 0.0f, 1.0f, 1.5f, nvgRGBA(0, 0, 0, 0));
    }
    if (m_accountBox) {
        m_accountBox->setFocusElevation(true, 0.0f, 1.0f, 1.5f, nvgRGBA(0, 0, 0, 0));
    }
    if (m_updateBadgeIcon) {
        m_updateBadgeIcon->setColor(pal.accent);
    }
    if (m_updateBadgeLabel) {
        m_updateBadgeLabel->setTextColor(pal.accentText);
    }
    if (m_menuBox) {
        m_menuBox->setSurfaceColors(pal.surfacePill, pal.surfacePillBorder, pal.cardBorderFocused);
        m_menuBox->setFocusBackgroundColor(pal.surfaceHover);
        m_menuBox->setSurfaceShadow(false, nvgRGBA(0, 0, 0, 0));
        m_menuBox->setFocusElevation(true, 0.0f, 1.0f, 1.5f, nvgRGBA(0, 0, 0, 0));
    }
    if (m_scrollFrame) {
        m_scrollFrame->setDarkTheme(m_isDarkTheme);
    }
    if (m_menuIcon) {
        m_menuIcon->setColor(pal.inkPrimary);
    }
    if (m_menuLabel) {
        m_menuLabel->setTextColor(pal.inkPrimary);
    }
    if (m_categoryBar) {
        m_categoryBar->setBackgroundColor(pal.headerBg);
        m_categoryBar->setLineColor(pal.hairline);
    }
    if (m_footer) {
        m_footer->setBackgroundColor(pal.footerBg);
        m_footer->setLineColor(pal.hairline);
    }
    for (auto* cap : m_footerKeycaps) {
        if (cap) {
            cap->setSurfaceColors(pal.surfacePill, pal.hairline);
        }
    }
    for (auto* capLbl : m_footerKeycapTexts) {
        if (capLbl) {
            capLbl->setTextColor(pal.inkSecondary);
        }
    }
    for (auto* actLbl : m_footerActionTexts) {
        if (actLbl) {
            actLbl->setTextColor(pal.inkTertiary);
        }
    }
    if (m_countLabel) {
        m_countLabel->setTextColor(pal.accentText);
    }
}

void LevelUpLobbyActivity::applyResponsiveLayout() {
    const LobbyLayoutMetrics lm = computeLobbyLayoutMetrics();
    const bool compact = lm.compactHeader;
    const bool ultraCompact = lm.contentW < 640.0f;
    const bool hideBrandText = lm.contentW < 590.0f;

    if (m_header) {
        m_header->setHeight(compact ? kLobbyHeaderHCompact : kLobbyHeaderH);
        m_header->setPadding(0.0f, lm.horizPad, 0.0f, lm.horizPad);
    }
    if (m_brandIcon) {
        const float iconSz = compact ? 28.0f : 36.0f;
        m_brandIcon->setDimensions(iconSz, iconSz);
    }
    if (m_brandLabel) {
        m_brandLabel->setFontSize(compact ? 19.0f : 23.0f);
        m_brandLabel->setVisibility(hideBrandText ? brls::Visibility::GONE
                                                  : brls::Visibility::VISIBLE);
    }
    if (m_modeBadgeBox) {
        m_modeBadgeBox->setVisibility(lm.showModeBadge ? brls::Visibility::VISIBLE
                                                       : brls::Visibility::GONE);
    }
    if (m_searchBox) {
        m_searchBox->setHeight(compact ? 38.0f : 42.0f);
        m_searchBox->setMinWidth(ultraCompact ? 84.0f : (compact ? 110.0f : 168.0f));
        m_searchBox->setMaxWidth(ultraCompact ? 124.0f : (compact ? 164.0f : 260.0f));
        m_searchBox->setPadding(
            0.0f, ultraCompact ? 10.0f : (compact ? 12.0f : 16.0f), 0.0f,
            ultraCompact ? 10.0f : (compact ? 12.0f : 16.0f));
    }
    if (m_accountBox) {
        m_accountBox->setHeight(compact ? 38.0f : 42.0f);
        m_accountBox->setPadding(
            0.0f, ultraCompact ? 10.0f : (compact ? 12.0f : 16.0f), 0.0f,
            ultraCompact ? 10.0f : (compact ? 12.0f : 16.0f));
    }
    if (m_accountAvatar) {
        const float avatarSz = compact ? 22.0f : 26.0f;
        m_accountAvatar->setDimensions(avatarSz, avatarSz);
        m_accountAvatar->setCornerRadius(avatarSz * 0.5f);
    }
    if (m_accountLabel) {
        m_accountLabel->setMaxWidth(
            ultraCompact ? 104.0f
                         : (compact ? 130.0f : (lm.contentW < 1000.0f ? 220.0f : 360.0f)));
    }
    if (m_menuLabel) {
        m_menuLabel->setVisibility(ultraCompact ? brls::Visibility::GONE
                                                : brls::Visibility::VISIBLE);
    }
    if (m_menuIcon) {
        m_menuIcon->setMarginRight(ultraCompact ? 0.0f : 8.0f);
    }
    if (m_menuBox) {
        m_menuBox->setHeight(compact ? 38.0f : 42.0f);
        m_menuBox->setPadding(
            0.0f, ultraCompact ? 11.0f : (compact ? 13.0f : 17.0f), 0.0f,
            ultraCompact ? 11.0f : (compact ? 13.0f : 17.0f));
    }
    const float catH = compact ? kLobbyCategoryHCompact : kLobbyCategoryH;
    if (m_categoryBar) {
        m_categoryBar->setHeight(catH);
        m_categoryBar->setPadding(0.0f, lm.horizPad, 0.0f, lm.horizPad);
    }
    if (m_categoryScroll) {
        m_categoryScroll->setHeight(catH);
    }
    if (m_categoryStrip) {
        m_categoryStrip->setHeight(catH);
        const float stripPadY = compact ? 9.0f : 12.0f;
        m_categoryStrip->setPadding(stripPadY, 0.0f, stripPadY, 0.0f);
    }
    // 可视宽度变了，重新把选中的标签滚回可视区（窄屏上标签栏是左右滚动的）。
    m_categoryScrollPending = true;
    if (m_footer) {
        m_footer->setHeight(compact ? kLobbyFooterHCompact : kLobbyFooterH);
        m_footer->setPadding(0.0f, lm.horizPad, 0.0f, lm.horizPad);
    }
    if (m_hintRow) {
        m_hintRow->setVisibility(lm.showFooterHints ? brls::Visibility::VISIBLE
                                                    : brls::Visibility::GONE);
    }
    if (m_creditSuffix) {
        m_creditSuffix->setVisibility(lm.compactCredit ? brls::Visibility::GONE
                                                       : brls::Visibility::VISIBLE);
    }
}

void LevelUpLobbyActivity::onResume() {
    // 回到大厅时把震动归零一次：上一局串流的强度、或 borealis clearVibration() 在
    // 手柄 style 变化时误写的满幅，都会让手柄在大厅里一直震。
    input::zeroAllVibrationDevices("lobby-resume");
    const auto newRecent = m_store.loadRecent(m_cfg.cred.userId);
    const auto newFavorites = m_store.loadFavorites(m_cfg.cred.userId);
    const bool recentChanged = (newRecent != m_recent);
    const bool favoritesChanged = (newFavorites != m_favorites);
    m_recent = newRecent;
    m_favorites = newFavorites;
    const bool prevDark = m_isDarkTheme;
    const bool nowDark = syncSystemDarkTheme();
    const bool themeChanged = (nowDark != prevDark);
    if (themeChanged) {
        m_isDarkTheme = nowDark;
        applyChromeTheme();
        m_needsGridRebuild = true;
    }
    const float scale = brls::Application::windowScale;
    const bool layoutChanged = displayMetricsChanged() ||
                               std::fabs(m_coverTexScale - scale) > 0.01f;
    if (layoutChanged) {
        applyResponsiveLayout();
    }
    updateHeaderUi();
    if (!m_cfg.cred.sessionKey.empty()) {
        const auto now = std::chrono::steady_clock::now();
        if (now >= m_nextUserInfoRefreshAllowed &&
            (m_lastUserInfoRefresh.time_since_epoch().count() == 0 ||
             now - m_lastUserInfoRefresh >= std::chrono::seconds(5)) &&
            isNetworkReady()) {
            refreshUserInfoAsync();
        }
    }
    const bool needsCategoryRefresh =
        (m_selectedCategory == "__RECENT__" && recentChanged) ||
        (m_selectedCategory == "__FAVORITES__" && favoritesChanged);
    if (needsCategoryRefresh || m_needsGridRebuild || themeChanged || layoutChanged) {
        m_needsGridRebuild = false;
        std::shared_ptr<std::atomic<bool>> alive = m_alive;
        brls::sync([this, alive]() {
            if (!alive->load()) return;
            if (!isForegroundActivity()) {
                m_needsGridRebuild = true;
                return;
            }
            applyResponsiveLayout();
            updateHeaderUi();
            rebuildCategoryStrip();
            rebuildGameGrid();
        });
    }
}

void LevelUpLobbyActivity::handleDisplayScaleChanged() {
    // 分辨率、窗口尺寸或 UI 缩放变化后，重新计算自适应布局与封面纹理预算。
    // 该回调由 Application::onWindowResized 通过 brls::delay 投递，运行在主线程。
    if (isExiting() || !m_alive->load() || !m_scrollFrame) {
        return;
    }
    const float scale = brls::Application::windowScale;
    const float cw = brls::Application::contentWidth;
    const float ch = brls::Application::contentHeight;
    const bool sizeOrScaleChanged =
        std::fabs(m_coverTexScale - scale) > 0.01f || displayMetricsChanged();

    if (!isForegroundActivity()) {
        if (sizeOrScaleChanged) {
            m_needsGridRebuild = true;
        }
        return;
    }
    if (!sizeOrScaleChanged) {
        updateHeaderUi();
        return;
    }
    applyResponsiveLayout();
    updateHeaderUi();
    logInfo("[Lobby] display changed (scale=" + std::to_string(scale) +
            ", content=" + std::to_string(static_cast<int>(cw)) + "x" +
            std::to_string(static_cast<int>(ch)) +
            ", window=" + std::to_string(static_cast<int>(brls::Application::windowWidth)) + "x" +
            std::to_string(static_cast<int>(brls::Application::windowHeight)) +
            "), rebuilding grid");
    rebuildGameGrid();
}

void LevelUpLobbyActivity::startCoverWorker() {
    if (m_coverThread.joinable()) {
        return;
    }
    {
        std::lock_guard lock(m_coverMu);
        m_coverStop = false;
    }
    m_coverThread = std::thread([this]() { coverWorkerLoop(); });
}

void LevelUpLobbyActivity::stopCoverWorker() {
    {
        std::lock_guard lock(m_coverMu);
        m_coverStop = true;
        m_coverQueue.clear();
    }
    {
        std::lock_guard lock(m_readyCoverMu);
        m_readyCoverQueue.clear();
    }
    m_coverCv.notify_all();
    if (m_coverThread.joinable()) {
        m_coverThread.join();
    }
}

void LevelUpLobbyActivity::coverWorkerLoop() {
    while (true) {
        CoverTask task;
        {
            std::unique_lock lock(m_coverMu);
            m_coverCv.wait(lock, [this]() { return m_coverStop || !m_coverQueue.empty(); });
            if (m_coverStop) {
                return;
            }
            task = std::move(m_coverQueue.front());
            m_coverQueue.pop_front();
        }

        if (isExiting() || !m_alive->load()) {
            return;
        }
        if (task.generation != m_gridGeneration.load()) {
            continue;
        }
        if (task.gameId.empty() && task.url.empty()) {
            continue;
        }

        std::vector<uint8_t> bytes;
        bool ok = m_store.loadCoverBytes(task.gameId, bytes);
        if (!ok || bytes.size() <= 16) {
            bytes.clear();
            if (!task.url.empty() && !m_lobbyCancel.load() && isNetworkReady()) {
                std::string err;
                if (api::Client::downloadBinary(task.url, bytes, &err, 2 * 1024 * 1024,
                                                &m_lobbyCancel) &&
                    bytes.size() > 16) {
                    m_store.saveCoverBytes(task.gameId, bytes);
                    ok = true;
                }
            }
        }

        if (!ok || bytes.size() <= 16) {
            continue;
        }

        std::vector<uint8_t> rgba;
        int imgW = 0;
        int imgH = 0;
        if (!decodeDownscaleToRgba(bytes.data(),
                                   bytes.size(),
                                   task.texMaxW > 0 ? task.texMaxW : 320,
                                   task.texMaxH > 0 ? task.texMaxH : 180,
                                   rgba,
                                   imgW,
                                   imgH)) {
            continue;
        }

        if (task.generation != m_gridGeneration.load()) {
            continue;
        }

        {
            std::lock_guard lock(m_readyCoverMu);
            ReadyCoverTask ready;
            ready.generation = task.generation;
            ready.target = task.target;
            ready.imgW = imgW;
            ready.imgH = imgH;
            ready.rgba = std::move(rgba);
            m_readyCoverQueue.push_back(std::move(ready));
        }
    }
}

void LevelUpLobbyActivity::flushReadyCovers(size_t maxPerFrame) {
    const uint64_t currentGen = m_gridGeneration.load();
    for (size_t i = 0; i < maxPerFrame; ++i) {
        ReadyCoverTask ready;
        {
            std::lock_guard lock(m_readyCoverMu);
            while (!m_readyCoverQueue.empty() && m_readyCoverQueue.front().generation != currentGen) {
                m_readyCoverQueue.pop_front();
            }
            if (m_readyCoverQueue.empty()) {
                return;
            }
            ready = std::move(m_readyCoverQueue.front());
            m_readyCoverQueue.pop_front();
        }
        if (ready.generation == m_gridGeneration.load() && ready.target) {
            applyRgbaTexture(ready.target, ready.rgba, ready.imgW, ready.imgH);
        }
    }
}

void LevelUpLobbyActivity::enqueueCover(
    const GameEntry& game, uint64_t gen, brls::Image* target, int texMaxW, int texMaxH) {
    if (!target || (game.gameId.empty() && game.coverUrl.empty())) {
        return;
    }
    {
        std::lock_guard lock(m_coverMu);
        if (m_coverStop) {
            return;
        }
        CoverTask task;
        task.gameId = game.gameId;
        task.url = game.coverUrl;
        task.generation = gen;
        task.target = target;
        task.texMaxW = texMaxW;
        task.texMaxH = texMaxH;
        m_coverQueue.push_back(std::move(task));
    }
    m_coverCv.notify_one();
}

void LevelUpLobbyActivity::updateHeaderUi() {
    const LobbyPalette& pal = currentLobbyPalette(m_isDarkTheme);

    if (m_modeBadge) {
        m_modeBadge->setText(detectDisplayBadge(m_cfg.handheldResolution));
        m_modeBadge->setTextColor(pal.modeBadgeText);
    }
    if (m_modeBadgeBox) {
        m_modeBadgeBox->setSurfaceColors(pal.modeBadgeBg, nvgRGBA(0, 0, 0, 0));
    }

    if (m_updateBadgeBox) {
        const updater::UpdateManifest* pending =
            m_gizletAvailableUpdate.has_value()
                ? &*m_gizletAvailableUpdate
                : (m_availableUpdate.has_value() ? &*m_availableUpdate : nullptr);
        if (pending != nullptr) {
            if (m_updateBadgeLabel) {
                m_updateBadgeLabel->setText("更新 v" + pending->version);
                m_updateBadgeLabel->setTextColor(pal.accentText);
            }
            if (m_updateBadgeIcon) {
                m_updateBadgeIcon->setColor(pal.accent);
            }
            m_updateBadgeBox->setSurfaceColors(
                pal.accentSoftBg, pal.cardBorderFocused, pal.accent);
            m_updateBadgeBox->setVisibility(brls::Visibility::VISIBLE);
        } else {
            m_updateBadgeBox->setVisibility(brls::Visibility::GONE);
        }
    }

    const bool compactHdr =
        (brls::Application::contentWidth > 100.0f && brls::Application::contentWidth < 760.0f);
    const bool ultraCompactHdr =
        (brls::Application::contentWidth > 100.0f && brls::Application::contentWidth < 640.0f);

    if (m_searchChip) {
        if (m_searchQuery.empty()) {
            m_searchChip->setText(ultraCompactHdr ? "搜索" : (compactHdr ? "搜索 (Y)" : "搜索游戏 (Y)"));
            m_searchChip->setTextColor(pal.inkTertiary);
            if (m_searchIcon) {
                m_searchIcon->setColor(pal.inkTertiary);
            }
            if (m_searchBox) {
                m_searchBox->setSurfaceColors(
                    pal.surfacePill, pal.surfacePillBorder, pal.cardBorderFocused);
                m_searchBox->setFocusBackgroundColor(pal.surfaceHover);
            }
        } else {
#ifdef __SWITCH__
            m_searchChip->setText(
                "搜索: " + truncateUtf8(m_searchQuery, 14) + " (Select 清除)");
#else
            if (compactHdr) {
                m_searchChip->setText("搜: " + truncateUtf8(m_searchQuery, ultraCompactHdr ? 3 : 6));
            } else {
                m_searchChip->setText("搜索: " + truncateUtf8(m_searchQuery, 14) + " (Select 清除)");
            }
#endif
            m_searchChip->setTextColor(pal.accentText);
            if (m_searchIcon) {
                m_searchIcon->setColor(pal.accent);
            }
            if (m_searchBox) {
                m_searchBox->setSurfaceColors(
                    pal.accentSoftBg, pal.cardBorderFocused, pal.accent);
            }
        }
    }

    if (m_accountLabel) {
        const bool showAvatar = !m_cfg.cred.sessionKey.empty() && m_avatarReady;
        if (m_accountAvatar) {
            m_accountAvatar->setVisibility(showAvatar ? brls::Visibility::VISIBLE
                                                      : brls::Visibility::GONE);
        }
        if (m_accountIcon) {
            m_accountIcon->setVisibility(showAvatar ? brls::Visibility::GONE
                                                    : brls::Visibility::VISIBLE);
        }
        if (m_cfg.cred.sessionKey.empty()) {
            if (m_accountIcon) {
                m_accountIcon->setKind(VectorIconKind::Key);
                m_accountIcon->setColor(pal.accountGuestIcon);
            }
            m_accountLabel->setText(ultraCompactHdr ? "登录" : (compactHdr ? "登录 (X)" : "扫码登录 (X)"));
            m_accountLabel->setTextColor(pal.accountGuestText);
            if (m_accountBox) {
                m_accountBox->setSurfaceColors(
                    pal.accountGuestBg, pal.accountGuestBorder, pal.cardBorderFocused);
            }
        } else if (m_hasUserInfo) {
            if (m_accountIcon) {
                m_accountIcon->setKind(VectorIconKind::User);
                m_accountIcon->setColor(pal.accountAuthedIcon);
            }
            char buf[240];
            const std::string rawNick =
                !m_userInfo.nickName.empty() ? m_userInfo.nickName
                                             : ("UID " + std::to_string(m_userInfo.userId));
            const std::string nick = truncateUtf8(rawNick, 14);
            const std::string hpStr = formatNumberWithCommas(m_userInfo.hpPower);
            const std::string mpStr = formatNumberWithCommas(m_userInfo.mpPower);
            if (!m_userInfo.vipExpireTime.empty()) {
                std::snprintf(buf,
                              sizeof(buf),
                              "%s · VIP · HP %s · MP %s",
                              nick.c_str(),
                              hpStr.c_str(),
                              mpStr.c_str());
            } else {
                std::snprintf(buf,
                              sizeof(buf),
                              "%s · HP %s · MP %s",
                              nick.c_str(),
                              hpStr.c_str(),
                              mpStr.c_str());
            }
            m_accountLabel->setText(buf);
            m_accountLabel->setTextColor(pal.accountAuthedText);
            if (m_accountBox) {
                m_accountBox->setSurfaceColors(
                    pal.accountAuthedBg, pal.accountAuthedBorder, pal.cardBorderFocused);
            }
        } else {
            if (m_accountIcon) {
                m_accountIcon->setKind(VectorIconKind::User);
                m_accountIcon->setColor(pal.accountAuthedIcon);
            }
            const std::string rawWho = !m_cfg.cred.nickName.empty()
                                           ? m_cfg.cred.nickName
                                           : ("UID " + std::to_string(m_cfg.cred.userId));
            m_accountLabel->setText(truncateUtf8(rawWho, 18) + " · 账号 (X)");
            m_accountLabel->setTextColor(pal.accountAuthedText);
            if (m_accountBox) {
                m_accountBox->setSurfaceColors(
                    pal.accountAuthedBg, pal.accountAuthedBorder, pal.cardBorderFocused);
            }
        }
    }

    if (m_accountHintLabel) {
        m_accountHintLabel->setText(m_cfg.cred.sessionKey.empty() ? "登录" : "账号");
    }
}

bool LevelUpLobbyActivity::isForegroundActivity() const {
    const auto& stack = brls::Application::getActivitiesStack();
    return stack.empty() || stack.back() == this;
}

bool LevelUpLobbyActivity::displayMetricsChanged() const {
    const float cw = brls::Application::contentWidth;
    const float ch = brls::Application::contentHeight;
    const float pw = static_cast<float>(brls::Application::windowWidth);
    const float ph = static_cast<float>(brls::Application::windowHeight);
    // 网格列数同时取决于逻辑宽度（可用宽度）与物理像素宽（高 DPI 兜底），
    // 所以两者任一变化都要重建，否则“物理分辨率变了但逻辑宽度没变”会留着旧列数。
    return (cw > 100.0f && std::fabs(m_lastLayoutW - cw) > 1.0f) ||
           (ch > 100.0f && std::fabs(m_lastLayoutH - ch) > 1.0f) ||
           (pw > 100.0f && std::fabs(m_lastLayoutPhysW - pw) > 0.5f) ||
           (ph > 100.0f && std::fabs(m_lastLayoutPhysH - ph) > 0.5f);
}

void LevelUpLobbyActivity::rebuildCategoryStrip() {
    if (!m_categoryStrip) {
        return;
    }
    if (!isForegroundActivity()) {
        m_needsGridRebuild = true;
        return;
    }
    const LobbyPalette& pal = currentLobbyPalette(m_isDarkTheme);
    m_categoryStrip->clearViews();
    m_categoryPillViews.clear();

    // 分类药丸尺寸（大屏默认档，窄屏收一档）；数字统一来自 lobby_grid_layout.hpp，
    // 与 computeLobbyLayoutMetrics 的高度预算保持一致。
    const LobbyLayoutMetrics stripLm = computeLobbyLayoutMetrics();
    const bool compactStrip = stripLm.compactHeader;
    const float pillH = compactStrip ? 32.0f : kLobbyPillH;
    const float pillFont = compactStrip ? 14.0f : kLobbyPillFont;
    const float pillPadX = compactStrip ? 13.0f : kLobbyPillPadX;
    const float pillGap = compactStrip ? 5.0f : kLobbyPillGap;
    const float capH = compactStrip ? 24.0f : kLobbyShoulderCapH;
    const float capMinW = compactStrip ? 26.0f : kLobbyShoulderCapMinW;
    const float capFont = compactStrip ? 11.5f : kLobbyShoulderCapFont;

    struct PillDef {
        std::string id;
        std::string label;
    };
    std::vector<PillDef> pills;
    pills.push_back({"__ALL__", "全部"});
    pills.push_back({"__RECENT__", "最近"});
    pills.push_back({"__FAVORITES__", "我的收藏"});
    for (const auto& cat : m_library.categories) {
        if (!cat.name.empty()) {
            pills.push_back({cat.name, cat.name});
        }
    }

    auto addShoulderCap = [&](const char* keyName, int delta, float marginLeft, float marginRight) {
        auto* cap = new StyledSurfaceBox(brls::Axis::ROW);
        cap->setHeight(capH);
        cap->setMinWidth(capMinW);
        cap->setPadding(0.0f, 8.0f, 0.0f, 8.0f);
        cap->setMarginLeft(marginLeft);
        cap->setMarginRight(marginRight);
        cap->setAlignItems(brls::AlignItems::CENTER);
        cap->setJustifyContent(brls::JustifyContent::CENTER);
        cap->setSurfaceRadius(8.0f);
        cap->setSurfaceBorderWidth(1.0f);
        cap->setSurfaceColors(pal.surfacePill, pal.hairline);

        auto* lbl = new brls::Label();
        lbl->setText(keyName);
        lbl->setFontSize(capFont);
        lbl->setTextColor(pal.inkTertiary);
        cap->addView(lbl);

        cap->addGestureRecognizer(new brls::TapGestureRecognizer(
            cap,
            [this, delta]() { cycleCategory(delta); },
            brls::TapGestureConfig(false, brls::SOUND_NONE, brls::SOUND_TOUCH_UNFOCUS, brls::SOUND_FOCUS_SIDEBAR)));
        m_categoryStrip->addView(cap);
    };

#ifdef __SWITCH__
    addShoulderCap("L", -1, 0.0f, 8.0f);
#else
    addShoulderCap("LB", -1, 0.0f, 8.0f);
#endif

    size_t selectedPill = 0;
    for (const auto& p : pills) {
        const bool active = (m_selectedCategory == p.id) && m_searchQuery.empty();
        auto* pill = new StyledSurfaceBox(brls::Axis::ROW);
        pill->setHeight(pillH);
        pill->setPadding(0.0f, pillPadX, 0.0f, pillPadX);
        pill->setMarginRight(pillGap);
        pill->setAlignItems(brls::AlignItems::CENTER);
        pill->setJustifyContent(brls::JustifyContent::CENTER);
        pill->setSurfaceRadius(kLobbyPillRadius);
        if (active) {
            pill->setSurfaceColors(pal.accent, nvgRGBA(0, 0, 0, 0));
            pill->setSurfaceBorderWidth(0.0f);
            pill->setSurfaceShadow(false, nvgRGBA(0, 0, 0, 0));
        } else {
            pill->setSurfaceColors(nvgRGBA(0, 0, 0, 0), nvgRGBA(0, 0, 0, 0));
            pill->setSurfaceBorderWidth(0.0f);
            pill->setSurfaceShadow(false, nvgRGBA(0, 0, 0, 0));
        }

        auto* lbl = new brls::Label();
        lbl->setText(p.label);
        lbl->setFontSize(pillFont);
        lbl->setTextColor(active ? nvgRGB(255, 255, 255) : pal.inkSecondary);
        pill->addView(lbl);

        const std::string catId = p.id;
        pill->addGestureRecognizer(new brls::TapGestureRecognizer(
            pill,
            [this, catId]() {
                m_selectedCategory = catId;
                m_searchQuery.clear();
                m_currentPage = 0;
                updateHeaderUi();
                rebuildCategoryStrip();
                rebuildGameGrid();
            },
            brls::TapGestureConfig(false, brls::SOUND_NONE, brls::SOUND_TOUCH_UNFOCUS, brls::SOUND_FOCUS_SIDEBAR)));

        m_categoryStrip->addView(pill);
        if (active) {
            selectedPill = m_categoryPillViews.size();
        }
        m_categoryPillViews.push_back(pill);
    }

#ifdef __SWITCH__
    addShoulderCap("R", 1, 4.0f, 0.0f);
#else
    addShoulderCap("RB", 1, 4.0f, 0.0f);
#endif

    // 窄屏 / 分类很多时标签栏会超出可视宽度：记下选中药丸，等这一帧布局跑完后
    // 由 run loop 订阅把它滚到中间，保证「我的收藏」「分类 N」这些右侧标签不至于看不见。
    m_categorySelectedPill = selectedPill;
    m_categoryScrollPending = true;
}

void LevelUpLobbyActivity::scrollCategoryStripToSelected(bool animated) {
    if (!m_categoryScroll || !m_categoryStrip) {
        m_categoryScrollPending = false;
        return;
    }
    if (m_categoryPillViews.empty()) {
        m_categoryScrollPending = false;
        return;
    }
    const size_t idx = std::min(m_categorySelectedPill, m_categoryPillViews.size() - 1);
    brls::View* pill = m_categoryPillViews[idx];
    const float viewW = m_categoryScroll->getWidth();
    // HScrollingFrame::getContentWidth() 是私有的，内容宽度就是内容视图（标签条）自身的宽度。
    const float contentW = m_categoryStrip->getWidth();
    // 布局（yoga）还没算完时先留着 pending，下一帧再试。
    if (!pill || viewW <= 1.0f || contentW <= 1.0f || pill->getWidth() <= 1.0f) {
        return;
    }
    m_categoryScrollPending = false;

    const float target =
        computeCategoryStripScrollTarget(pill->getLocalX(), pill->getWidth(), viewW, contentW);
    m_categoryScroll->setContentOffsetX(target, animated);
}

std::vector<GameEntry> LevelUpLobbyActivity::currentFilteredGames() const {
    if (!m_searchQuery.empty()) {
        return matchGames(m_library.games, m_searchQuery);
    }

    if (m_selectedCategory == "__ALL__") {
        return m_library.games;
    }

    if (m_selectedCategory == "__RECENT__") {
        std::unordered_map<std::string, const GameEntry*> byId;
        byId.reserve(m_library.games.size());
        for (const auto& g : m_library.games) {
            byId[g.gameId] = &g;
        }
        std::vector<GameEntry> out;
        for (const auto& r : m_recent) {
            auto it = byId.find(r.gameId);
            if (it != byId.end()) {
                out.push_back(*it->second);
            }
        }
        return out;
    }

    if (m_selectedCategory == "__FAVORITES__") {
        std::unordered_map<std::string, const GameEntry*> byId;
        byId.reserve(m_library.games.size());
        for (const auto& g : m_library.games) {
            byId[g.gameId] = &g;
        }
        std::vector<GameEntry> out;
        for (const auto& favId : m_favorites) {
            auto it = byId.find(favId);
            if (it != byId.end()) {
                out.push_back(*it->second);
            }
        }
        return out;
    }

    std::vector<GameEntry> out;
    for (const auto& g : m_library.games) {
        if (std::find(g.categories.begin(), g.categories.end(), m_selectedCategory) !=
            g.categories.end()) {
            out.push_back(g);
        }
    }
    return out;
}

bool LevelUpLobbyActivity::isFavoriteGame(std::string_view gameId) const {
    return std::find(m_favorites.begin(), m_favorites.end(), gameId) != m_favorites.end();
}

bool LevelUpLobbyActivity::toggleFavoriteGame(const GameEntry& game) {
    const bool added = m_store.toggleFavorite(m_cfg.cred.userId, game.gameId, m_favorites);
    auto it = m_detailCache.find(game.gameId);
    if (it != m_detailCache.end()) {
        it->second.collected = added;
        it->second.game.collected = added;
    }
    m_needsGridRebuild = true;
    syncFavoriteRemoteAsync(game.gameId, added);
    return added;
}

void LevelUpLobbyActivity::syncFavoriteRemoteAsync(const std::string& gameId, bool collect) {
    if (m_cfg.cred.sessionKey.empty() || gameId.empty() || !isNetworkReady()) {
        return;
    }
    if (m_favThread.joinable()) {
        m_favThread.join();
    }
    const std::string deviceId = m_cfg.deviceId;
    const api::Credentials cred = m_cfg.cred;
    std::shared_ptr<std::atomic<bool>> alive = m_alive;

    m_favThread = std::thread([this, alive, deviceId, cred, gameId, collect]() {
        api::Client client(deviceId, cred);
        std::string err;
        const bool ok = collect
                            ? client.collectGame(gameId, &err, &m_lobbyCancel)
                            : client.uncollectGame(gameId, &err, &m_lobbyCancel);
        if (!ok && !err.empty()) {
            logWarn("[Lobby] syncFavoriteRemoteAsync(" + gameId + ", " +
                    std::string(collect ? "collect" : "uncollect") + ") failed: " + err);
            brls::sync([alive, collect, err]() {
                if (alive->load()) {
                    brls::Application::notify(
                        std::string(collect ? "云端收藏同步失败: " : "云端取消收藏失败: ") + err);
                }
            });
        }
    });
}

void LevelUpLobbyActivity::rebuildGameGrid() {
    if (!m_scrollFrame) {
        return;
    }
    if (!isForegroundActivity()) {
        m_needsGridRebuild = true;
        return;
    }

    const LobbyPalette& pal = currentLobbyPalette(m_isDarkTheme);
    const uint64_t gen = m_gridGeneration.fetch_add(1) + 1;
    {
        std::lock_guard lock(m_coverMu);
        m_coverQueue.clear();
    }
    {
        std::lock_guard lock(m_readyCoverMu);
        m_readyCoverQueue.clear();
    }

    const LobbyLayoutMetrics lm = computeLobbyLayoutMetrics();
    m_lastLayoutW = lm.contentW;
    m_lastLayoutH = lm.contentH;
    m_lastLayoutPhysW = lm.physW;
    m_lastLayoutPhysH = lm.physH;

    const std::vector<GameEntry> games = currentFilteredGames();
    const size_t gamesPerPage = std::max<size_t>(1, lm.gamesPerPage);
    m_totalPages = std::max<size_t>(1, (games.size() + gamesPerPage - 1) / gamesPerPage);
    if (m_currentPage >= m_totalPages) {
        m_currentPage = m_totalPages - 1;
    }
    const size_t startIdx = m_currentPage * gamesPerPage;
    const size_t endIdx = std::min(games.size(), startIdx + gamesPerPage);

    if (m_countLabel) {
        m_countLabel->setTextColor(pal.accentText);
        if (m_totalPages > 1) {
            m_countLabel->setText("第 " + std::to_string(m_currentPage + 1) + "/" +
                                  std::to_string(m_totalPages) + " 页 · 共 " +
                                  std::to_string(games.size()) + " 款");
        } else {
            m_countLabel->setText("共 " + std::to_string(games.size()) + " 款游戏");
        }
    }

    logInfo("[Lobby] rebuildGameGrid: total=" + std::to_string(games.size()) +
            " cols=" + std::to_string(lm.cols) +
            " rows=" + std::to_string(lm.rows) +
            " perPage=" + std::to_string(lm.gamesPerPage) +
            " card=" + std::to_string(static_cast<int>(lm.cardW)) + "x" +
            std::to_string(static_cast<int>(lm.cardH)) +
            " gap=" + std::to_string(static_cast<int>(lm.colGap)) +
            " availW=" + std::to_string(static_cast<int>(lm.availW())) +
            " gridW=" + std::to_string(static_cast<int>(lm.gridW)) +
            " fill=" + (lm.fillsWidth() ? "yes" : "NO") +
            " window=" + std::to_string(static_cast<int>(lm.physW)) + "x" +
            std::to_string(static_cast<int>(lm.physH)) +
            " content=" + std::to_string(static_cast<int>(lm.contentW)) + "x" +
            std::to_string(static_cast<int>(lm.contentH)) +
            " scale=" + std::to_string(lm.scale) +
            " page=" + std::to_string(m_currentPage + 1) + "/" + std::to_string(m_totalPages) +
            " showing=" + std::to_string(endIdx > startIdx ? (endIdx - startIdx) : 0));

    auto* gridBox = new CulledGridBox();
    gridBox->setHeight(brls::View::AUTO);
    gridBox->setPadding(16.0f, lm.horizPad, 24.0f, lm.horizPad);
    gridBox->setAlignItems(brls::AlignItems::STRETCH);

    brls::View* firstCard = nullptr;

    if (games.empty()) {
        auto* emptyBox = new brls::Box(brls::Axis::COLUMN);
        emptyBox->setHeight(std::min(360.0f, lm.contentH * 0.55f));
        emptyBox->setJustifyContent(brls::JustifyContent::CENTER);
        emptyBox->setAlignItems(brls::AlignItems::CENTER);

        auto* emptyLabel = new brls::Label();
        if (!m_searchQuery.empty()) {
#ifdef __SWITCH__
            emptyLabel->setText("未找到与 \"" + m_searchQuery + "\" 匹配的游戏（按 - 键清除搜索）");
#else
            emptyLabel->setText("未找到与 \"" + m_searchQuery + "\" 匹配的游戏（按 Select 或点「清除搜索」）");
#endif
        } else if (m_selectedCategory == "__RECENT__") {
            emptyLabel->setText("暂无最近游玩记录，请先启动一款游戏！");
        } else if (m_selectedCategory == "__FAVORITES__") {
            emptyLabel->setText("暂无收藏游戏，打开游戏详情可点击加入收藏！");
        } else {
#ifdef __SWITCH__
            emptyLabel->setText("当前分类暂无游戏，可按 - 键刷新在线目录");
#else
            emptyLabel->setText("当前分类暂无游戏，可按 Select 或点「刷新在线游戏库」");
#endif
        }
        emptyLabel->setFontSize(lm.compactHeader ? 16.0f : 19.0f);
        emptyLabel->setSingleLine(false);
        emptyLabel->setHorizontalAlign(brls::HorizontalAlign::CENTER);
        emptyLabel->setMaxWidth(std::max(260.0f, lm.contentW - 2.0f * lm.horizPad));
        emptyLabel->setTextColor(pal.inkSecondary);
        emptyBox->addView(emptyLabel);

        if (!m_searchQuery.empty()) {
            auto* btnRow = new brls::Box(brls::Axis::ROW);
            btnRow->setMarginTop(18.0f);
            btnRow->setJustifyContent(brls::JustifyContent::CENTER);

            auto* retrySearchBtn = new ApplePillButton(
                "重新输入关键词 (Y)", AppleButtonTone::Primary, pal, 44.0f, 12.0f);
            retrySearchBtn->setMinWidth(180.0f);
            retrySearchBtn->setMarginRight(12.0f);
            retrySearchBtn->registerClickAction([this](brls::View*) {
                openSearchIme();
                return true;
            });
            btnRow->addView(retrySearchBtn);

            auto* clearSearchBtn = new ApplePillButton(
#ifdef __SWITCH__
                "清除搜索 (-)",
#else
                "清除搜索 (Select)",
#endif
                AppleButtonTone::Secondary, pal, 44.0f, 12.0f);
            clearSearchBtn->setMinWidth(150.0f);
            clearSearchBtn->registerClickAction([this](brls::View*) {
                m_searchQuery.clear();
                m_currentPage = 0;
                updateHeaderUi();
                rebuildCategoryStrip();
                rebuildGameGrid();
                return true;
            });
            btnRow->addView(clearSearchBtn);

            emptyBox->addView(btnRow);
            firstCard = retrySearchBtn;
        }

        gridBox->addView(emptyBox);
    } else {
        const size_t kCols = lm.cols;
        const CoverTexBounds covBounds = coverTextureBounds(lm.cardW);
        if (std::fabs(m_coverTexScale - brls::Application::windowScale) > 0.01f) {
            m_coverTexScale = brls::Application::windowScale;
            logInfo("[Lobby] cover texture budget " + std::to_string(covBounds.maxW) + "x" +
                    std::to_string(covBounds.maxH) + " (uiScale=" +
                    std::to_string(m_coverTexScale) + ")");
        }
        std::vector<std::vector<brls::View*>> gridCards;
        ApplePillButton* prevBtn = nullptr;
        ApplePillButton* nextBtn = nullptr;

        for (size_t i = startIdx; i < endIdx; i += kCols) {
            auto* row = new FocusedLastRowBox();
            row->setHeight(brls::View::AUTO);
            row->setJustifyContent(brls::JustifyContent::FLEX_START);
            row->setMarginBottom(lm.rowGap);
            std::vector<brls::View*> rowCards;

            for (size_t c = 0; c < kCols && (i + c) < endIdx; ++c) {
                const GameEntry& game = games[i + c];
                // 行尾不留间隔：cols*cardW + (cols-1)*colGap 正好等于可用宽度，
                // 这样每行都会铺满，不会在最后一个游戏右边留下一条大空白。
                const bool lastInRow = (c + 1 >= kCols) || ((i + c + 1) >= endIdx);

                auto* card = new StyledSurfaceBox(brls::Axis::COLUMN);
                card->setWidth(lm.cardW);
                card->setHeight(lm.cardH);
                card->setMarginRight(lastInRow ? 0.0f : lm.colGap);
                card->setSurfaceRadius(14.0f);
                card->setSurfaceColors(pal.cardBg, pal.cardBorder, pal.cardBorderFocused);
                card->setSurfaceBorderWidth(1.0f);
                card->setDrawBorderAfterChildren(true);
                card->setSurfaceShadow(
                    true, pal.cardShadowInner, pal.cardShadowFocused, 2.0f, 14.0f, 1.0f);
                card->setFocusElevation(
                    true,
                    8.0f,
                    1.045f,
                    1.35f,
                    m_isDarkTheme ? nvgRGBA(0, 0, 0, 210) : nvgRGBA(15, 23, 42, 105));
                card->setHideHighlight(true);
                card->setFocusable(true);

                // 竖版封面容器：全卡片铺满，圆角 14px 裁剪，底部叠加半透明游戏信息条
                auto* imgFrame = new brls::Box(brls::Axis::COLUMN);
                imgFrame->setWidth(lm.cardW);
                imgFrame->setHeight(lm.cardH);
                imgFrame->setBackgroundColor(pal.cardCoverPh);
                imgFrame->setCornerRadius(14.0f);
                imgFrame->setClipsToBounds(true);

                auto* img = new brls::Image();
                img->setDimensions(lm.cardW, lm.cardH);
                img->setScalingType(brls::ImageScalingType::FILL);
                img->setCornerRadius(14.0f);
                imgFrame->addView(img);

                auto* overlayBar = new StyledSurfaceBox(brls::Axis::COLUMN);
                overlayBar->setPositionType(brls::PositionType::ABSOLUTE);
                overlayBar->setPositionBottom(0.0f);
                overlayBar->setPositionLeft(0.0f);
                overlayBar->setPositionRight(0.0f);
                overlayBar->setPadding(24.0f, 10.0f, 10.0f, 10.0f);
                overlayBar->setVerticalGradient(nvgRGBA(10, 12, 18, 0), nvgRGBA(10, 12, 18, 228));
                overlayBar->setSurfaceBorderWidth(0.0f);
                overlayBar->setSurfaceRadii(0.0f, 0.0f, 14.0f, 14.0f);

                auto* title = new SmoothScaleLabel();
                title->setText(game.name.empty() ? game.fullName : game.name);
                title->setFontSize(lm.titleFontSize);
                title->setSingleLine(true);
                title->setTextColor(nvgRGBA(240, 244, 252, 228));
                title->setMarginBottom(3.0f);
                overlayBar->addView(title);

                auto* tag = new SmoothScaleLabel();
                const std::string catText = joinGameCategories(game.categories);
                tag->setText(catText.empty() ? "云游戏" : catText);
                tag->setFontSize(lm.tagFontSize);
                tag->setSingleLine(true);
                tag->setTextColor(nvgRGBA(215, 224, 240, 200));
                overlayBar->addView(tag);

                card->setFocusAccentLabel(
                    title, nvgRGBA(240, 244, 252, 228), nvgRGB(255, 255, 255));
                card->setFocusAccentLabel(
                    tag, nvgRGBA(215, 224, 240, 200), nvgRGB(145, 205, 255));

                if (isFavoriteGame(game.gameId)) {
                    auto* favBadge = new StyledSurfaceBox(brls::Axis::ROW);
                    favBadge->setPositionType(brls::PositionType::ABSOLUTE);
                    favBadge->setPositionTop(10.0f);
                    favBadge->setPositionRight(10.0f);
                    favBadge->setDimensions(24.0f, 24.0f);
                    favBadge->setAlignItems(brls::AlignItems::CENTER);
                    favBadge->setJustifyContent(brls::JustifyContent::CENTER);
                    favBadge->setSurfaceRadius(12.0f);
                    favBadge->setSurfaceColors(
                        nvgRGBA(15, 23, 42, 175), nvgRGBA(255, 255, 255, 56));
                    favBadge->setSurfaceBorderWidth(1.0f);

                    auto* starIcon = new VectorIconView(
                        VectorIconKind::Star, 13.0f, nvgRGB(255, 204, 0));
                    favBadge->addView(starIcon);
                    imgFrame->addView(favBadge);
                }

                imgFrame->addView(overlayBar);
                card->addView(imgFrame);

                card->registerClickAction([this, game](brls::View*) {
                    openGameDetailModal(game);
                    return true;
                });
                card->addGestureRecognizer(new brls::TapGestureRecognizer(card));

                if (!firstCard) {
                    firstCard = card;
                }
                rowCards.push_back(card);
                row->addView(card);

                enqueueCover(game, gen, img, covBounds.maxW, covBounds.maxH);
            }
            if (!rowCards.empty()) {
                gridCards.push_back(std::move(rowCards));
            }
            gridBox->addView(row);
        }

        if (m_totalPages > 1) {
            auto* pagerRow = new brls::Box(brls::Axis::ROW);
            pagerRow->setHeight(58.0f);
            pagerRow->setMarginTop(8.0f);
            pagerRow->setJustifyContent(brls::JustifyContent::CENTER);
            pagerRow->setAlignItems(brls::AlignItems::CENTER);

            const bool hasPrev = m_currentPage > 0;
            prevBtn = new ApplePillButton(
#ifdef __SWITCH__
                "上一页 (ZL)",
#else
                "上一页 (LT)",
#endif
                AppleButtonTone::Secondary, pal, 42.0f, 12.0f);
            if (!hasPrev) {
                prevBtn->setTextColor(pal.inkTertiary);
                prevBtn->setAlpha(0.55f);
            }
            prevBtn->setMinWidth(std::min(160.0f, lm.contentW * 0.28f));
            prevBtn->setMarginRight(lm.compactHeader ? 12.0f : 20.0f);
            prevBtn->registerAction(
                "确认",
                brls::BUTTON_A,
                [this](brls::View*) {
                    changePage(-1);
                    return true;
                },
                false,
                false,
                brls::SOUND_NONE);
            pagerRow->addView(prevBtn);

            auto* pageLbl = new brls::Label();
            pageLbl->setText("第 " + std::to_string(m_currentPage + 1) + " / " +
                             std::to_string(m_totalPages) + " 页");
            pageLbl->setFontSize(15.5f);
            pageLbl->setTextColor(pal.inkSecondary);
            pageLbl->setMarginRight(lm.compactHeader ? 12.0f : 20.0f);
            pagerRow->addView(pageLbl);

            const bool hasNext = (m_currentPage + 1) < m_totalPages;
            nextBtn = new ApplePillButton(
#ifdef __SWITCH__
                "下一页 (ZR)",
#else
                "下一页 (RT)",
#endif
                AppleButtonTone::Secondary, pal, 42.0f, 12.0f);
            if (!hasNext) {
                nextBtn->setTextColor(pal.inkTertiary);
                nextBtn->setAlpha(0.55f);
            }
            nextBtn->setMinWidth(std::min(160.0f, lm.contentW * 0.28f));
            nextBtn->registerAction(
                "确认",
                brls::BUTTON_A,
                [this](brls::View*) {
                    changePage(1);
                    return true;
                },
                false,
                false,
                brls::SOUND_NONE);
            pagerRow->addView(nextBtn);

            gridBox->addView(pagerRow);
        }

        // 显式绑定垂直导航路由，避免 Borealis Box::getDefaultFocus() 导致跨行上下翻时左右跳列
        for (size_t r = 0; r < gridCards.size(); ++r) {
            for (size_t c = 0; c < gridCards[r].size(); ++c) {
                brls::View* card = gridCards[r][c];
                if (r > 0) {
                    card->setCustomNavigationRoute(brls::FocusDirection::UP, gridCards[r - 1][c]);
                }
                if (r + 1 < gridCards.size()) {
                    const size_t nextCol = std::min(c, gridCards[r + 1].size() - 1);
                    card->setCustomNavigationRoute(brls::FocusDirection::DOWN, gridCards[r + 1][nextCol]);
                } else if (prevBtn && nextBtn) {
                    card->setCustomNavigationRoute(
                        brls::FocusDirection::DOWN, c < (kCols / 2) ? static_cast<brls::View*>(prevBtn)
                                                                    : static_cast<brls::View*>(nextBtn));
                }
            }
        }
        if (!gridCards.empty() && !gridCards.back().empty() && prevBtn && nextBtn) {
            prevBtn->setCustomNavigationRoute(brls::FocusDirection::UP, gridCards.back().front());
            nextBtn->setCustomNavigationRoute(brls::FocusDirection::UP, gridCards.back().back());
        }
    }

    m_scrollFrame->setContentView(gridBox);
    m_scrollFrame->setContentOffsetY(0.0f, false);

    const auto& stack = brls::Application::getActivitiesStack();
    if (!stack.empty() && stack.back() == this) {
        brls::Application::giveFocus(firstCard ? firstCard : static_cast<brls::View*>(m_scrollFrame));
    }
}

void LevelUpLobbyActivity::openSearchIme() {
    // Use our own on-screen keyboard (also used in stream): Gizlet OS and
    // dArkOS have no system input method, so brls::ImeManager cannot be used.
    auto keyboard = std::make_shared<VirtualKeyboardOverlay>();
    auto* view = new LobbyKeyboardView(keyboard, m_isDarkTheme);
    std::shared_ptr<std::atomic<bool>> alive = m_alive;
    auto modalOpen = std::make_shared<std::atomic<bool>>(true);

    // Apply the search only when the keyboard is confirmed. Rebuilding the
    // lobby grid and pushing a notification on every typed letter caused a
    // full-screen blue flash on the R36S and stole frames from the UI.
    keyboard->setTextCallbacks(
        nullptr,
        [this, alive](const std::string& text) {
            if (!alive->load()) {
                return;
            }
            m_searchQuery = text;
            m_currentPage = 0;
            updateHeaderUi();
            rebuildCategoryStrip();
            rebuildGameGrid();
        },
        [modalOpen]() {
            if (modalOpen->exchange(false)) {
                brls::sync([]() {
                    brls::Application::popActivity(brls::TransitionAnimation::NONE);
                });
            }
        });

    view->setHideHighlight(true);
    view->setFocusable(true);
    view->registerAction(
        "取消",
        brls::BUTTON_B,
        [keyboard](brls::View*) {
            if (keyboard->isOpen()) {
                keyboard->close();
            }
            return true;
        },
        false,
        false,
        brls::SOUND_BACK);
    view->registerAction(
        "输入",
        brls::BUTTON_A,
        [](brls::View*) { return true; },
        false,
        false,
        brls::SOUND_CLICK);

    keyboard->openForText(m_searchQuery);
    brls::Application::pushActivity(new TranslucentModalActivity(view),
                                    brls::TransitionAnimation::NONE);
    brls::Application::giveFocus(view);
}

void LevelUpLobbyActivity::cycleCategory(int delta) {
    std::vector<std::string> ids;
    ids.push_back("__ALL__");
    ids.push_back("__RECENT__");
    ids.push_back("__FAVORITES__");
    for (const auto& c : m_library.categories) {
        if (!c.name.empty()) {
            ids.push_back(c.name);
        }
    }
    if (ids.empty()) {
        return;
    }
    int cur = 0;
    for (size_t i = 0; i < ids.size(); ++i) {
        if (ids[i] == m_selectedCategory) {
            cur = static_cast<int>(i);
            break;
        }
    }
    const int n = static_cast<int>(ids.size());
    const int next = ((cur + delta) % n + n) % n;
    m_selectedCategory = ids[next];
    m_searchQuery.clear();
    m_currentPage = 0;
    updateHeaderUi();
    rebuildCategoryStrip();
    rebuildGameGrid();
}

void LevelUpLobbyActivity::changePage(int delta) {
    if (m_totalPages <= 1) {
        brls::Application::getAudioPlayer()->play(brls::SOUND_FOCUS_ERROR);
        return;
    }
    const int next = std::clamp<int>(
        static_cast<int>(m_currentPage) + delta, 0, static_cast<int>(m_totalPages) - 1);
    if (static_cast<size_t>(next) != m_currentPage) {
        m_currentPage = static_cast<size_t>(next);
        brls::Application::getAudioPlayer()->play(brls::SOUND_CLICK_SIDEBAR);
        rebuildGameGrid();
    } else {
        brls::Application::getAudioPlayer()->play(brls::SOUND_FOCUS_ERROR);
    }
}

void LevelUpLobbyActivity::openGameDetailModal(const GameEntry& game) {
    const LobbyPalette& pal = currentLobbyPalette(m_isDarkTheme);

    auto* backdrop = new brls::Box(brls::Axis::COLUMN);
    backdrop->setJustifyContent(brls::JustifyContent::CENTER);
    backdrop->setAlignItems(brls::AlignItems::CENTER);
    backdrop->setBackgroundColor(pal.modalBackdrop);

    const float cw =
        brls::Application::contentWidth > 0.0f ? brls::Application::contentWidth : 1280.0f;
    const float ch =
        brls::Application::contentHeight > 0.0f ? brls::Application::contentHeight : 720.0f;
    const bool compact = cw < 760.0f;
    const bool shortScreen = ch < 520.0f;
    const float panelW = std::min(760.0f, cw * 0.94f);

    auto* panel = new StyledSurfaceBox(brls::Axis::COLUMN);
    panel->setWidth(panelW);
    panel->setPadding(compact ? 16.0f : 24.0f);
    panel->setSurfaceRadius(20.0f);
    panel->setSurfaceColors(pal.modalBg, pal.modalBorder);
    panel->setSurfaceBorderWidth(1.0f);
    panel->setSurfaceShadow(
        true, pal.modalShadowInner, nvgRGBA(0, 0, 0, 0), 12.0f, 30.0f, 2.0f);
    panel->setAlignItems(brls::AlignItems::STRETCH);

    auto* topRow = new brls::Box(brls::Axis::ROW);
    topRow->setMarginBottom(shortScreen ? 10.0f : 14.0f);

    float detCoverW =
        compact ? std::clamp(panelW * 0.25f, 110.0f, kDetailCoverWidth) : kDetailCoverWidth;
    if (shortScreen) {
        const float maxCoverWByHeight =
            (ch * 0.36f) * (kDetailCoverWidth / kDetailCoverHeight);
        detCoverW = std::max(84.0f, std::min(detCoverW, maxCoverWByHeight));
    }
    const float detCoverH = std::round(detCoverW * (kDetailCoverHeight / kDetailCoverWidth));

    auto* cover = new brls::Image();
    cover->setDimensions(detCoverW, detCoverH);
    cover->setScalingType(brls::ImageScalingType::FILL);
    cover->setCornerRadius(12.0f);
    cover->setMarginRight(compact ? 14.0f : 20.0f);
    std::vector<uint8_t> coverBytes;
    if (m_store.loadCoverBytes(game.gameId, coverBytes) && coverBytes.size() > 16) {
        std::vector<uint8_t> rgba;
        int imgW = 0;
        int imgH = 0;
        const CoverTexBounds detailBounds = coverTextureBounds(detCoverW);
        if (decodeDownscaleToRgba(coverBytes.data(),
                                  coverBytes.size(),
                                  detailBounds.maxW,
                                  detailBounds.maxH,
                                  rgba,
                                  imgW,
                                  imgH)) {
            applyRgbaTexture(cover, rgba, imgW, imgH);
        } else {
            logWarn("[Lobby] detail cover decode failed: " + game.gameId);
        }
    }
    topRow->addView(cover);

    auto* meta = new brls::Box(brls::Axis::COLUMN);
    meta->setGrow(1.0f);

    auto* title = new brls::Label();
    title->setText(game.name.empty() ? game.fullName : game.name);
    title->setFontSize(23.0f);
    title->setTextColor(pal.inkPrimary);
    title->setMarginBottom(4.0f);
    meta->addView(title);

    if (!game.fullName.empty() && game.fullName != game.name) {
        auto* sub = new brls::Label();
        sub->setText(game.fullName);
        sub->setFontSize(13.5f);
        sub->setTextColor(pal.inkSecondary);
        sub->setMarginBottom(6.0f);
        meta->addView(sub);
    }

    auto* catPill = new StyledSurfaceBox(brls::Axis::ROW);
    catPill->setPadding(4.0f, 10.0f, 4.0f, 10.0f);
    catPill->setSurfaceRadius(8.0f);
    catPill->setSurfaceColors(pal.accentSoftBg, nvgRGBA(0, 0, 0, 0));
    catPill->setSurfaceBorderWidth(0.0f);
    catPill->setAlignSelf(brls::AlignSelf::FLEX_START);
    catPill->setMarginBottom(8.0f);

    auto* catLbl = new brls::Label();
    catLbl->setText("分类: " + joinGameCategories(game.categories) + "  ·  ID: " + game.gameId);
    catLbl->setFontSize(12.5f);
    catLbl->setTextColor(pal.accentText);
    catPill->addView(catLbl);
    meta->addView(catPill);

    auto formatDetailStats = [](const api::GameDetailInfo& d) -> std::string {
        std::string s = "游玩时长: " + formatPlayedDuration(d.playedDuration);
        s += "  ·  最后游玩: " + (d.lastPlayTime.empty() ? std::string("无") : d.lastPlayTime);
        return s;
    };
    auto formatExtraMeta = [](const api::GameDetailInfo& d) -> std::string {
        std::string s;
        if (!d.publishers.empty()) {
            s += "发行: " + joinStrings(d.publishers);
        }
        if (!d.publishTime.empty()) {
            if (!s.empty()) s += "  ·  ";
            s += "发售: " + d.publishTime;
        }
        if (!d.textLang.empty()) {
            if (!s.empty()) s += "  ·  ";
            s += "语言: " + joinStrings(d.textLang);
        }
        return s;
    };

    const auto cachedIt = m_detailCache.find(game.gameId);
    const bool hasCached = (cachedIt != m_detailCache.end());
    const bool canFetchRemote = !m_cfg.cred.sessionKey.empty() && isNetworkReady();

    auto* playStatsLbl = new brls::Label();
    if (hasCached) {
        playStatsLbl->setText(formatDetailStats(cachedIt->second));
    } else if (canFetchRemote) {
        playStatsLbl->setText("游玩时长: 同步中...  ·  最后游玩: 同步中...");
    } else {
        playStatsLbl->setText("游玩时长: 暂无记录  ·  最后游玩: 无");
    }
    playStatsLbl->setFontSize(13.0f);
    playStatsLbl->setTextColor(pal.inkPrimary);
    playStatsLbl->setMarginBottom(4.0f);
    meta->addView(playStatsLbl);

    auto* extraMetaLbl = new brls::Label();
    if (hasCached) {
        const std::string extra = formatExtraMeta(cachedIt->second);
        extraMetaLbl->setText(extra);
        extraMetaLbl->setVisibility(extra.empty() ? brls::Visibility::GONE : brls::Visibility::VISIBLE);
    } else {
        extraMetaLbl->setVisibility(brls::Visibility::GONE);
    }
    extraMetaLbl->setFontSize(12.5f);
    extraMetaLbl->setSingleLine(true);
    extraMetaLbl->setTextColor(pal.inkTertiary);
    extraMetaLbl->setMarginBottom(8.0f);
    meta->addView(extraMetaLbl);

    const std::string initialDesc =
        (hasCached && !cachedIt->second.game.description.empty())
            ? cachedIt->second.game.description
            : game.description;
    auto* descLbl = new brls::Label();
    descLbl->setText(initialDesc.empty()
                         ? std::string("暂无游戏介绍。")
                         : truncateUtf8(initialDesc, shortScreen ? 120 : 480));
    descLbl->setFontSize(14.0f);
    descLbl->setSingleLine(false);
    descLbl->setTextColor(pal.inkSecondary);
    meta->addView(descLbl);

    topRow->addView(meta);
    panel->addView(topRow);

    auto* cfgCard = new StyledSurfaceBox(brls::Axis::ROW);
    cfgCard->setPadding(10.0f, 14.0f, 10.0f, 14.0f);
    cfgCard->setMarginBottom(shortScreen ? 10.0f : 18.0f);
    cfgCard->setSurfaceRadius(12.0f);
    cfgCard->setSurfaceColors(pal.modalSurface, pal.hairline);
    cfgCard->setSurfaceBorderWidth(1.0f);

    char cfgBuf[160];
    std::snprintf(cfgBuf,
                  sizeof(cfgBuf),
#ifdef __SWITCH__
                  "输出: %s  ·  HD震动: %s (%d%%)",
#else
                  "清晰度: %s  ·  手柄震动: %s (%d%%)",
#endif
                  detectDisplayBadge(m_cfg.handheldResolution).c_str(),
                  m_cfg.rumbleEnabled ? "开" : "关",
                  m_cfg.rumbleStrength);
    auto* cfgLbl = new brls::Label();
    cfgLbl->setText(cfgBuf);
    cfgLbl->setFontSize(13.5f);
    cfgLbl->setSingleLine(false);
    cfgLbl->setTextColor(pal.inkSecondary);
    cfgCard->addView(cfgLbl);
    panel->addView(cfgCard);

    auto closed = std::make_shared<std::atomic<bool>>(false);
    auto closeModal = [closed](std::function<void()> afterClose = nullptr) {
        if (!closed->exchange(true)) {
            brls::sync([after = std::move(afterClose)]() {
                brls::Application::popActivity(brls::TransitionAnimation::NONE);
                if (after) {
                    after();
                }
            });
        }
    };

    auto* btnRow = new brls::Box(brls::Axis::ROW);
    btnRow->setJustifyContent(brls::JustifyContent::FLEX_END);

    auto* favBtn = new ApplePillButton(
        isFavoriteGame(game.gameId) ? "取消收藏 (X)" : "加入收藏 (X)",
        AppleButtonTone::Secondary,
        pal,
        46.0f,
        13.0f);
    favBtn->setMinWidth(compact ? 116.0f : 148.0f);
    favBtn->setMarginRight(compact ? 8.0f : 12.0f);
    auto doToggleFav = [this, game, favBtn]() {
        const bool nowFav = toggleFavoriteGame(game);
        favBtn->setText(nowFav ? "取消收藏 (X)" : "加入收藏 (X)");
        const std::string displayName = game.name.empty() ? game.fullName : game.name;
        brls::Application::notify(nowFav ? ("已收藏：" + displayName) : ("已取消收藏：" + displayName));
    };
    favBtn->registerClickAction([doToggleFav](brls::View*) {
        doToggleFav();
        return true;
    });
    btnRow->addView(favBtn);

    auto* backBtn = new ApplePillButton("返回", AppleButtonTone::Secondary, pal, 46.0f, 13.0f);
    backBtn->setMinWidth(compact ? 84.0f : 112.0f);
    backBtn->setMarginRight(compact ? 8.0f : 12.0f);
    backBtn->registerClickAction([closeModal](brls::View*) {
        closeModal();
        return true;
    });
    btnRow->addView(backBtn);

    auto* startBtn = new ApplePillButton(
        m_cfg.cred.sessionKey.empty() ? "扫码登录并启动" : "启动云游戏",
        AppleButtonTone::Primary,
        pal,
        46.0f,
        13.0f);
    startBtn->setMinWidth(compact ? 148.0f : 196.0f);
    std::shared_ptr<std::atomic<bool>> alive = m_alive;
    startBtn->registerClickAction([this, alive, game, closeModal](brls::View*) {
        closeModal([this, alive, game]() {
            if (!alive->load()) {
                return;
            }
            if (m_cfg.cred.sessionKey.empty()) {
                m_pendingLaunchGame = game;
                brls::Application::notify("请先扫码登录 LevelUp 账号");
                openQrLoginModal();
            } else {
                launchGame(game);
            }
        });
        return true;
    });
    btnRow->addView(startBtn);

    panel->addView(btnRow);
    backdrop->addView(panel);

    backdrop->registerAction(
        "关闭",
        brls::BUTTON_B,
        [closeModal](brls::View*) {
            closeModal();
            return true;
        },
        false,
        false,
        brls::SOUND_BACK);
    backdrop->registerAction(
        "收藏/取消",
        brls::BUTTON_X,
        [doToggleFav](brls::View*) {
            doToggleFav();
            return true;
        },
        false,
        false,
        brls::SOUND_CLICK);

    brls::Application::pushActivity(new TranslucentModalActivity(backdrop),
                                    brls::TransitionAnimation::NONE);
    brls::Application::giveFocus(startBtn);

    if (canFetchRemote) {
        if (m_detailThread.joinable()) {
            m_detailThread.join();
        }
        const std::string deviceId = m_cfg.deviceId;
        const api::Credentials cred = m_cfg.cred;
        const std::string gameId = game.gameId;
        m_detailThread = std::thread([this,
                                      alive,
                                      closed,
                                      deviceId,
                                      cred,
                                      gameId,
                                      playStatsLbl,
                                      extraMetaLbl,
                                      descLbl,
                                      favBtn,
                                      formatDetailStats,
                                      formatExtraMeta]() {
            api::Client client(deviceId, cred);
            api::GameDetailInfo detail;
            std::string err;
            const bool ok = client.getGameDetailFull(gameId, detail, &err, &m_lobbyCancel);
            brls::sync([this,
                        alive,
                        closed,
                        ok,
                        gameId,
                        detail = std::move(detail),
                        playStatsLbl,
                        extraMetaLbl,
                        descLbl,
                        favBtn,
                        formatDetailStats,
                        formatExtraMeta]() {
                if (!alive->load()) {
                    return;
                }
                if (!ok) {
                    if (!closed->load()) {
                        playStatsLbl->setText("游玩时长: 暂无记录  ·  最后游玩: 无");
                    }
                    return;
                }
                m_detailCache[gameId] = detail;
                // Sync favorite state from server detail
                const bool currentlyFav = isFavoriteGame(gameId);
                if (detail.collected != currentlyFav) {
                    if (detail.collected) {
                        m_favorites.insert(m_favorites.begin(), gameId);
                    } else {
                        m_favorites.erase(
                            std::remove(m_favorites.begin(), m_favorites.end(), gameId),
                            m_favorites.end());
                    }
                    m_store.saveFavorites(m_cfg.cred.userId, m_favorites);
                    m_needsGridRebuild = true;
                }
                if (closed->load()) {
                    return;
                }
                playStatsLbl->setText(formatDetailStats(detail));
                const std::string extra = formatExtraMeta(detail);
                if (!extra.empty()) {
                    extraMetaLbl->setText(extra);
                    extraMetaLbl->setVisibility(brls::Visibility::VISIBLE);
                }
                if (!detail.game.description.empty()) {
                    descLbl->setText(truncateUtf8(detail.game.description, 480));
                }
                favBtn->setText(detail.collected ? "取消收藏 (X)" : "加入收藏 (X)");
            });
        });
    }
}

void LevelUpLobbyActivity::launchGame(const GameEntry& game) {
    if (m_prewarmCancel) {
        m_prewarmCancel->store(true);
    }
    m_recent = m_store.recordRecent(m_cfg.cred.userId, game.gameId);
    std::shared_ptr<std::atomic<bool>> alive = m_alive;
    auto* streamView = new LevelUpStreamView(
        game,
        m_cfg,
        m_store,
        [this, alive](const AppConfig& updated) {
            if (!alive->load()) {
                return;
            }
            m_cfg = updated;
            levelup::feedback::applyConfig(
                m_cfg.uiSoundEnabled, m_cfg.uiHapticEnabled, m_cfg.rumbleEnabled, m_cfg.rumbleStrength);
        });
    brls::Application::pushActivity(new brls::Activity(streamView),
                                    brls::TransitionAnimation::FADE);
}

void LevelUpLobbyActivity::openQrLoginModal() {
    m_qrCancel.store(true);
    if (m_qrThread.joinable()) {
        m_qrThread.join();
    }
    m_qrCancel.store(false);

    const bool isDarkSnapshot = m_isDarkTheme;
    const LobbyPalette& pal = currentLobbyPalette(isDarkSnapshot);

    auto* backdrop = new brls::Box(brls::Axis::COLUMN);
    backdrop->setJustifyContent(brls::JustifyContent::CENTER);
    backdrop->setAlignItems(brls::AlignItems::CENTER);
    backdrop->setBackgroundColor(pal.modalBackdrop);

    const float cw =
        brls::Application::contentWidth > 0.0f ? brls::Application::contentWidth : 1280.0f;
    const float ch =
        brls::Application::contentHeight > 0.0f ? brls::Application::contentHeight : 720.0f;
    const float panelW = std::min(460.0f, cw * 0.92f);
    const float qrSize = std::clamp(std::min(panelW - 72.0f, ch * 0.44f), 140.0f, 252.0f);

    auto* panel = new StyledSurfaceBox(brls::Axis::COLUMN);
    panel->setWidth(panelW);
    panel->setPadding(ch < 540.0f ? 16.0f : 24.0f);
    panel->setSurfaceRadius(20.0f);
    panel->setSurfaceColors(pal.modalBg, pal.modalBorder);
    panel->setSurfaceBorderWidth(1.0f);
    panel->setSurfaceShadow(
        true, pal.modalShadowInner, nvgRGBA(0, 0, 0, 0), 12.0f, 30.0f, 2.0f);
    panel->setAlignItems(brls::AlignItems::CENTER);

    auto* title = new brls::Label();
    title->setText("扫码登录 LevelUp 账号");
    title->setFontSize(ch < 540.0f ? 19.0f : 22.0f);
    title->setTextColor(pal.inkPrimary);
    title->setMarginBottom(ch < 540.0f ? 10.0f : 16.0f);
    panel->addView(title);

    auto* qrFrame = new StyledSurfaceBox(brls::Axis::COLUMN);
    qrFrame->setDimensions(qrSize + 16.0f, qrSize + 16.0f);
    qrFrame->setPadding(8.0f);
    qrFrame->setSurfaceRadius(14.0f);
    qrFrame->setSurfaceColors(nvgRGB(255, 255, 255), pal.hairline);
    qrFrame->setSurfaceBorderWidth(1.0f);
    qrFrame->setJustifyContent(brls::JustifyContent::CENTER);
    qrFrame->setAlignItems(brls::AlignItems::CENTER);
    qrFrame->setMarginBottom(ch < 540.0f ? 10.0f : 14.0f);

    auto* qrImg = new brls::Image();
    qrImg->setDimensions(qrSize, qrSize);
    qrImg->setScalingType(brls::ImageScalingType::FIT);
    qrFrame->addView(qrImg);
    panel->addView(qrFrame);

    auto* statusLbl = new brls::Label();
    statusLbl->setText("正在获取登录二维码...");
    statusLbl->setFontSize(15.0f);
    statusLbl->setHorizontalAlign(brls::HorizontalAlign::CENTER);
    statusLbl->setSingleLine(false);
    statusLbl->setTextColor(pal.inkSecondary);
    statusLbl->setMarginBottom(ch < 540.0f ? 10.0f : 16.0f);
    panel->addView(statusLbl);

    std::shared_ptr<std::atomic<bool>> alive = m_alive;
    auto modalOpen = std::make_shared<std::atomic<bool>>(true);
    auto closeQr = [this, alive, modalOpen]() {
        m_qrCancel.store(true);
        if (modalOpen->exchange(false)) {
            brls::sync([this, alive]() {
                brls::Application::popActivity(brls::TransitionAnimation::NONE);
                if (alive->load()) {
                    m_pendingLaunchGame.reset();
                }
            });
        }
    };

    auto* cancelBtn = new ApplePillButton("取消", AppleButtonTone::Secondary, pal, 44.0f, 13.0f);
    cancelBtn->setMinWidth(150.0f);
    cancelBtn->registerClickAction([closeQr](brls::View*) {
        closeQr();
        return true;
    });
    panel->addView(cancelBtn);

    backdrop->addView(panel);
    backdrop->registerAction(
        "取消",
        brls::BUTTON_B,
        [closeQr](brls::View*) {
            closeQr();
            return true;
        },
        false,
        false,
        brls::SOUND_BACK);

    brls::Application::pushActivity(new TranslucentModalActivity(backdrop),
                                    brls::TransitionAnimation::NONE);
    brls::Application::giveFocus(cancelBtn);

    std::string deviceId = m_cfg.deviceId;

    m_qrThread = std::thread([this, alive, modalOpen, qrImg, statusLbl, deviceId, isDarkSnapshot]() {
        api::Client client(deviceId, {});
        api::QRCodeResult qr;
        std::string err;
        if (!client.getQRCode(qr, &err)) {
            brls::sync([alive, modalOpen, statusLbl, err, isDarkSnapshot]() {
                if (!alive->load() || !modalOpen->load()) return;
                statusLbl->setText("获取二维码失败: " + err);
                statusLbl->setTextColor(currentLobbyPalette(isDarkSnapshot).dangerText);
            });
            return;
        }

        std::vector<uint8_t> jpeg = base64Decode(qr.buffer);
        std::vector<uint8_t> rgba;
        int qrW = 0;
        int qrH = 0;
        const bool decodedQr =
            !jpeg.empty() && decodeDownscaleToRgba(jpeg.data(), jpeg.size(), 360, 360, rgba, qrW, qrH);
        brls::sync([alive,
                    modalOpen,
                    qrImg,
                    statusLbl,
                    decodedQr,
                    qrW,
                    qrH,
                    isDarkSnapshot,
                    imgData = std::move(rgba)]() {
            if (!alive->load() || !modalOpen->load()) return;
            if (decodedQr) {
                applyRgbaTexture(qrImg, imgData, qrW, qrH);
            }
            statusLbl->setText("请使用微信 / LevelUp App 扫码登录");
            statusLbl->setTextColor(currentLobbyPalette(isDarkSnapshot).accentText);
        });

        for (int attempt = 0; attempt < 90; ++attempt) {
            for (int step = 0; step < 20; ++step) {
                if (!alive->load() || m_qrCancel.load() || !modalOpen->load()) {
                    return;
                }
                std::this_thread::sleep_for(std::chrono::milliseconds(100));
            }

            api::LoginStateResult st;
            std::string pollErr;
            if (!client.pollQRCodeState(qr.codeId, st, &pollErr)) {
                continue;
            }

            if (st.state == 1) {
                brls::sync([alive, modalOpen, statusLbl, isDarkSnapshot]() {
                    if (!alive->load() || !modalOpen->load()) return;
                    statusLbl->setText("已扫描，请在手机上点击确认登录...");
                    statusLbl->setTextColor(currentLobbyPalette(isDarkSnapshot).warnText);
                });
            } else if (st.state == 2 && !st.sessionKey.empty()) {
                api::Credentials cred;
                cred.sessionKey = st.sessionKey;
                cred.ciKey = st.ciKey;
                cred.secretKey = st.secretKey;

                api::Client authed(deviceId, cred);
                api::UserInfo info;
                std::string uerr;
                const bool gotUser = authed.getUserInfo(info, &uerr);
                if (gotUser && info.userId > 0) {
                    cred.userId = info.userId;
                    cred.nickName = info.nickName;
                    cred.mobile = info.mobile;
                }

                // 登录成功立刻拉一次头像，顶栏不用等下一轮刷新
                std::vector<uint8_t> avatarRgba;
                int avatarW = 0;
                int avatarH = 0;
                bool gotAvatar = false;
                if (gotUser && info.userId > 0 && !info.headImg.empty() && !m_lobbyCancel.load()) {
                    gotAvatar = fetchAvatarRgba(info.headImg, &m_lobbyCancel, avatarRgba, avatarW, avatarH);
                }

                brls::sync([this,
                            alive,
                            modalOpen,
                            cred,
                            info,
                            gotUser,
                            gotAvatar,
                            avatarRgba = std::move(avatarRgba),
                            avatarW,
                            avatarH]() {
                    if (!alive->load()) return;
                    if (modalOpen->exchange(false)) {
                        brls::Application::popActivity(brls::TransitionAnimation::NONE);
                    }
                    m_cfg.cred = cred;
                    if (gotUser && info.userId > 0) {
                        m_userInfo = info;
                        m_hasUserInfo = true;
                        if (info.headImg != m_avatarUrlLoaded) {
                            resetAvatarState();
                        }
                        applyAvatarResult(
                            gotAvatar, info.headImg, std::move(avatarRgba), avatarW, avatarH);
                    } else {
                        resetAvatarState();
                    }
                    m_store.saveConfig(m_cfg);
                    m_recent = m_store.loadRecent(m_cfg.cred.userId);
                    m_favorites = m_store.loadFavorites(m_cfg.cred.userId);
                    updateHeaderUi();
                    rebuildGameGrid();

                    const std::string displayWho =
                        !m_cfg.cred.nickName.empty() ? m_cfg.cred.nickName
                                                     : ("UID " + std::to_string(m_cfg.cred.userId));
                    brls::Application::notify("登录成功：" + displayWho);

                    if (m_pendingLaunchGame.has_value()) {
                        GameEntry pending = *m_pendingLaunchGame;
                        m_pendingLaunchGame.reset();
                        launchGame(pending);
                    } else {
                        refreshOnlineDataAsync(false);
                    }
                });
                return;
            } else if (st.state >= 3) {
                brls::sync([alive, modalOpen, statusLbl, isDarkSnapshot]() {
                    if (!alive->load() || !modalOpen->load()) return;
                    statusLbl->setText("二维码已过期，请点击取消后重试");
                    statusLbl->setTextColor(currentLobbyPalette(isDarkSnapshot).dangerText);
                });
                return;
            }
        }

        brls::sync([alive, modalOpen, statusLbl, isDarkSnapshot]() {
            if (!alive->load() || !modalOpen->load()) return;
            statusLbl->setText("扫码超时，请重试");
            statusLbl->setTextColor(currentLobbyPalette(isDarkSnapshot).dangerText);
        });
    });
}

void LevelUpLobbyActivity::openAccountModal() {
    const LobbyPalette& pal = currentLobbyPalette(m_isDarkTheme);

    auto* backdrop = new brls::Box(brls::Axis::COLUMN);
    backdrop->setJustifyContent(brls::JustifyContent::CENTER);
    backdrop->setAlignItems(brls::AlignItems::CENTER);
    backdrop->setBackgroundColor(pal.modalBackdrop);

    const float cw =
        brls::Application::contentWidth > 0.0f ? brls::Application::contentWidth : 1280.0f;
    const float ch =
        brls::Application::contentHeight > 0.0f ? brls::Application::contentHeight : 720.0f;
    auto* panel = new StyledSurfaceBox(brls::Axis::COLUMN);
    panel->setWidth(std::min(640.0f, cw * 0.94f));
    panel->setHeight(std::min(620.0f, ch * 0.92f));
    panel->setPadding(22.0f);
    panel->setSurfaceRadius(20.0f);
    panel->setSurfaceColors(pal.modalBg, pal.modalBorder);
    panel->setSurfaceBorderWidth(1.0f);
    panel->setSurfaceShadow(
        true, pal.modalShadowInner, nvgRGBA(0, 0, 0, 0), 12.0f, 30.0f, 2.0f);
    panel->setAlignItems(brls::AlignItems::STRETCH);

    auto* headerRow = new brls::Box(brls::Axis::ROW);
    headerRow->setJustifyContent(brls::JustifyContent::CENTER);
    headerRow->setAlignItems(brls::AlignItems::CENTER);
    headerRow->setMarginBottom(12.0f);

    if (m_avatarReady && !m_avatarRgba.empty() && m_avatarTexW > 0 && m_avatarTexH > 0) {
        auto* avatarImg = new brls::Image();
        avatarImg->setDimensions(34.0f, 34.0f);
        avatarImg->setScalingType(brls::ImageScalingType::FILL);
        avatarImg->setCornerRadius(17.0f);
        avatarImg->setMarginRight(10.0f);
        applyRgbaTexture(avatarImg, m_avatarRgba, m_avatarTexW, m_avatarTexH);
        headerRow->addView(avatarImg);
    } else {
        auto* avatarIcon = new VectorIconView(VectorIconKind::User, 24.0f, pal.accountAuthedIcon);
        avatarIcon->setMarginRight(10.0f);
        headerRow->addView(avatarIcon);
    }

    auto* title = new brls::Label();
    title->setText("LevelUp 账号管理");
    title->setFontSize(22.0f);
    title->setTextColor(pal.inkPrimary);
    headerRow->addView(title);
    panel->addView(headerRow);

    auto* contentScroll = new AppleScrollingFrame(m_isDarkTheme);
    contentScroll->setGrow(1.0f);
    contentScroll->setMarginBottom(12.0f);
    contentScroll->setScrollingBehavior(brls::ScrollingBehavior::CENTERED);
    contentScroll->setEdgeFade(true, pal.modalBg);

    auto* contentBox = new brls::Box(brls::Axis::COLUMN);
    contentBox->setHeight(brls::View::AUTO);
    contentBox->setPadding(0.0f, 10.0f, 0.0f, 0.0f);
    contentBox->setAlignItems(brls::AlignItems::STRETCH);

    auto* infoCard = new StyledSurfaceBox(brls::Axis::COLUMN);
    infoCard->setGrow(1.0f);
    infoCard->setPadding(14.0f, 16.0f, 14.0f, 16.0f);
    infoCard->setMarginBottom(12.0f);
    infoCard->setSurfaceRadius(14.0f);
    infoCard->setSurfaceColors(pal.modalSurface, pal.hairline);
    infoCard->setSurfaceBorderWidth(1.0f);

    std::string summary;
    const std::string nick = !m_cfg.cred.nickName.empty() ? m_cfg.cred.nickName : "未知";
    summary += "昵称: " + nick + "    UID: " + std::to_string(m_cfg.cred.userId) + "\n";
    if (m_hasUserInfo) {
        summary += "VIP 到期: " +
                   (m_userInfo.vipExpireTime.empty() ? std::string("无/未知") : m_userInfo.vipExpireTime) +
                   "\n";
        summary += "HP: " + formatNumberWithCommas(m_userInfo.hpPower) +
                   "  |  MP: " + formatNumberWithCommas(m_userInfo.mpPower) +
                   "  (" + (m_userInfo.idleTime ? "当前闲时" : "当前忙时") + ")";
    } else {
        summary += "点击下方“刷新账号与在线游戏库”获取最新 VIP / HP / MP 余额。";
    }

    auto* infoLbl = new brls::Label();
    infoLbl->setText(summary);
    infoLbl->setFontSize(15.5f);
    infoLbl->setSingleLine(false);
    infoLbl->setTextColor(pal.inkPrimary);
    infoCard->addView(infoLbl);
    contentBox->addView(infoCard);

    if (m_hasPowerProducts) {
        const std::string rateText = formatPowerRateSummary(m_powerProducts);
        if (!rateText.empty()) {
            auto* rateCard = new StyledSurfaceBox(brls::Axis::COLUMN);
            rateCard->setPadding(12.0f, 14.0f, 12.0f, 14.0f);
            rateCard->setSurfaceRadius(12.0f);
            rateCard->setSurfaceColors(pal.modalSurface, pal.hairline);
            rateCard->setSurfaceBorderWidth(1.0f);

            auto* rateLbl = new brls::Label();
            rateLbl->setText(rateText);
            rateLbl->setFontSize(13.5f);
            rateLbl->setSingleLine(false);
            rateLbl->setTextColor(pal.inkSecondary);
            rateCard->addView(rateLbl);
            contentBox->addView(rateCard);
        }
    }

    contentScroll->setContentView(contentBox);
    panel->addView(contentScroll);

    std::shared_ptr<std::atomic<bool>> alive = m_alive;
    auto closed = std::make_shared<std::atomic<bool>>(false);
    auto closeModal = [closed](std::function<void()> afterClose = nullptr) {
        if (!closed->exchange(true)) {
            brls::sync([after = std::move(afterClose)]() {
                brls::Application::popActivity(brls::TransitionAnimation::NONE);
                if (after) {
                    after();
                }
            });
        }
    };

    auto makeBtn = [&pal](const std::string& label, AppleButtonTone tone) {
        auto* btn = new ApplePillButton(label, tone, pal, 46.0f, 13.0f);
        btn->setGrow(1.0f);
        return btn;
    };

    auto* btnRow1 = new brls::Box(brls::Axis::ROW);
    btnRow1->setMarginBottom(10.0f);

    auto* refreshBtn = makeBtn("刷新账号与在线游戏库", AppleButtonTone::Primary);
    refreshBtn->setMarginRight(10.0f);
    refreshBtn->registerClickAction([this, alive, closeModal](brls::View*) {
        closeModal([this, alive]() {
            if (alive->load()) {
                refreshOnlineDataAsync(true);
            }
        });
        return true;
    });
    btnRow1->addView(refreshBtn);

    auto* rescanBtn = makeBtn("切换账号 (扫码登录)", AppleButtonTone::Secondary);
    rescanBtn->registerClickAction([this, alive, closeModal](brls::View*) {
        closeModal([this, alive]() {
            if (alive->load()) {
                openQrLoginModal();
            }
        });
        return true;
    });
    btnRow1->addView(rescanBtn);
    panel->addView(btnRow1);

    auto* btnRow2 = new brls::Box(brls::Axis::ROW);

    auto* logoutBtn = makeBtn("退出登录 (登出)", AppleButtonTone::Destructive);
    logoutBtn->setMarginRight(10.0f);
    logoutBtn->registerClickAction([this, alive, closeModal](brls::View*) {
        closeModal([this, alive]() {
            if (!alive->load()) {
                return;
            }
            m_cfg.cred = {};
            m_hasUserInfo = false;
            m_userInfo = {};
            m_hasPowerProducts = false;
            m_powerProducts = {};
            resetAvatarState();
            m_detailCache.clear();
            m_store.saveConfig(m_cfg);
            m_recent = m_store.loadRecent(0);
            m_favorites = m_store.loadFavorites(0);
            updateHeaderUi();
            rebuildGameGrid();
            brls::Application::notify("已安全退出登录");
        });
        return true;
    });
    btnRow2->addView(logoutBtn);

    auto* closeBtn = makeBtn("返回", AppleButtonTone::Secondary);
    closeBtn->registerClickAction([closeModal](brls::View*) {
        closeModal();
        return true;
    });
    btnRow2->addView(closeBtn);
    panel->addView(btnRow2);

    backdrop->addView(panel);
    backdrop->registerAction(
        "返回",
        brls::BUTTON_B,
        [closeModal](brls::View*) {
            closeModal();
            return true;
        },
        false,
        false,
        brls::SOUND_BACK);

    brls::Application::pushActivity(new TranslucentModalActivity(backdrop),
                                    brls::TransitionAnimation::NONE);
    brls::Application::giveFocus(refreshBtn);
}

void LevelUpLobbyActivity::openQuickMenuModal() {
    const LobbyPalette& pal = currentLobbyPalette(m_isDarkTheme);

    const float cw =
        brls::Application::contentWidth > 0.0f ? brls::Application::contentWidth : 1280.0f;
    const float ch =
        brls::Application::contentHeight > 0.0f ? brls::Application::contentHeight : 720.0f;
    // 640x480 R36S: 8 menu rows plus a title overflowed the bottom of the
    // screen. Switch to a denser layout on short screens so "退出游戏" stays
    // fully inside the panel.
    const bool compactMenu = ch < 560.0f || cw < 760.0f;
#ifdef __SWITCH__
    float topPad = 104.0f;
    const AppletType appletType = appletGetAppletType();
    if (appletType != AppletType_Application && appletType != AppletType_SystemApplication) {
        topPad = 136.0f;
    }
#else
    float topPad = compactMenu ? 20.0f : 104.0f;
#endif

    auto* backdrop = new brls::Box(brls::Axis::COLUMN);
    backdrop->setJustifyContent(brls::JustifyContent::FLEX_START);
    backdrop->setAlignItems(brls::AlignItems::FLEX_END);
    backdrop->setPadding(topPad,
                         compactMenu ? 10.0f : (cw < 760.0f ? 12.0f : 24.0f),
                         compactMenu ? 10.0f : 24.0f,
                         compactMenu ? 10.0f : 24.0f);
    backdrop->setBackgroundColor(pal.modalBackdrop);

    auto* panel = new StyledSurfaceBox(brls::Axis::COLUMN);
    panel->setWidth(std::min(compactMenu ? 312.0f : 328.0f, cw * 0.90f));
    panel->setPadding(compactMenu ? 8.0f : 12.0f);
    panel->setSurfaceRadius(18.0f);
    panel->setSurfaceColors(pal.modalBg, pal.modalBorder);
    panel->setSurfaceBorderWidth(1.0f);
    panel->setSurfaceShadow(
        true, pal.modalShadowInner, nvgRGBA(0, 0, 0, 0), 12.0f, 28.0f, 2.0f);
    panel->setAlignItems(brls::AlignItems::STRETCH);

    auto* menuTitle = new brls::Label();
    menuTitle->setText(std::string("快捷菜单  ·  v") + APP_VERSION);
    menuTitle->setFontSize(compactMenu ? 11.5f : 12.5f);
    menuTitle->setTextColor(pal.inkTertiary);
    if (compactMenu) {
        menuTitle->setMargins(0.0f, 4.0f, 4.0f, 6.0f);
    } else {
        menuTitle->setMargins(2.0f, 8.0f, 8.0f, 8.0f);
    }
    panel->addView(menuTitle);

    std::shared_ptr<std::atomic<bool>> alive = m_alive;
    auto closed = std::make_shared<std::atomic<bool>>(false);
    auto closeMenu = [closed](std::function<void()> afterClose = nullptr) {
        if (!closed->exchange(true)) {
            brls::sync([after = std::move(afterClose)]() {
                brls::Application::popActivity(brls::TransitionAnimation::NONE);
                if (after) {
                    after();
                }
            });
        }
    };

    auto addItem = [&](VectorIconKind iconKind,
                       NVGcolor iconCol,
                       const std::string& label,
                       const std::string& hint,
                       std::function<void()> onTap,
                       bool destructive = false) -> StyledSurfaceBox* {
        auto* row = new StyledSurfaceBox(brls::Axis::ROW);
        row->setHeight(compactMenu ? 34.0f : 44.0f);
        row->setPadding(0.0f, compactMenu ? 10.0f : 12.0f, 0.0f, compactMenu ? 10.0f : 12.0f);
        row->setMarginBottom(compactMenu ? 3.0f : 6.0f);
        row->setAlignItems(brls::AlignItems::CENTER);
        row->setJustifyContent(brls::JustifyContent::SPACE_BETWEEN);
        row->setSurfaceRadius(11.0f);
        if (destructive) {
            // 危险项（退出游戏）：淡红底 + 红边 + 红字，和上面的常规项区分开
            row->setSurfaceColors(
                pal.isDark ? nvgRGBA(255, 69, 58, 34) : nvgRGBA(220, 38, 38, 20),
                pal.isDark ? nvgRGBA(255, 69, 58, 82) : nvgRGBA(220, 38, 38, 56),
                pal.isDark ? nvgRGBA(255, 96, 96, 230) : nvgRGBA(220, 38, 38, 210));
            row->setFocusBackgroundColor(
                pal.isDark ? nvgRGBA(255, 69, 58, 56) : nvgRGBA(220, 38, 38, 34));
        } else {
            row->setSurfaceColors(pal.modalSurface, pal.hairline, pal.cardBorderFocused);
            row->setFocusBackgroundColor(pal.isDark ? nvgRGB(54, 58, 69) : nvgRGB(255, 255, 255));
        }
        row->setSurfaceBorderWidth(1.0f);
        row->setHideHighlight(true);
        row->setFocusElevation(true, 0.0f, 1.0f, 1.35f, nvgRGBA(0, 0, 0, 0));
        row->setFocusable(true);

        auto* left = new brls::Box(brls::Axis::ROW);
        left->setAlignItems(brls::AlignItems::CENTER);

        auto* icon = new VectorIconView(iconKind, compactMenu ? 15.0f : 17.0f, iconCol);
        icon->setMarginRight(compactMenu ? 8.0f : 10.0f);
        left->addView(icon);

        auto* titleLbl = new brls::Label();
        titleLbl->setText(label);
        titleLbl->setFontSize(compactMenu ? 13.5f : 15.0f);
        titleLbl->setTextColor(destructive ? pal.dangerText : pal.inkPrimary);
        left->addView(titleLbl);
        row->addView(left);

        auto* right = new brls::Box(brls::Axis::ROW);
        right->setAlignItems(brls::AlignItems::CENTER);
        if (!hint.empty()) {
            auto* hintLbl = new brls::Label();
            hintLbl->setText(hint);
            hintLbl->setFontSize(compactMenu ? 11.0f : 12.5f);
            hintLbl->setTextColor(pal.inkTertiary);
            hintLbl->setMarginRight(6.0f);
            right->addView(hintLbl);
        }
        right->addView(new VectorIconView(VectorIconKind::ChevronRight, compactMenu ? 10.0f : 12.0f, pal.inkTertiary));
        row->addView(right);

        row->registerClickAction([onTap = std::move(onTap)](brls::View*) {
            onTap();
            return true;
        });
        row->addGestureRecognizer(new brls::TapGestureRecognizer(row));
        panel->addView(row);
        return row;
    };

    auto* settingsItem = addItem(VectorIconKind::Settings, pal.accent, "设置中心", "", [this, alive, closeMenu]() {
        closeMenu([this, alive]() {
            if (alive->load()) {
                openSettingsModal();
            }
        });
    });

    addItem(VectorIconKind::Guide, pal.accent, "游玩历史", "时长记录", [this, alive, closeMenu]() {
        closeMenu([this, alive]() {
            if (alive->load()) {
                openPlayHistoryModal();
            }
        });
    });

    addItem(VectorIconKind::Guide, pal.accent, "操作说明", "按键指南", [this, alive, closeMenu]() {
        closeMenu([this, alive]() {
            if (alive->load()) {
                openControlsGuideModal();
            }
        });
    });

    if (m_cfg.cred.sessionKey.empty()) {
        addItem(VectorIconKind::Key, pal.accountGuestIcon, "扫码登录", "X", [this, alive, closeMenu]() {
            closeMenu([this, alive]() {
                if (alive->load()) {
                    openQrLoginModal();
                }
            });
        });
    } else {
        addItem(VectorIconKind::User, pal.accountAuthedIcon, "账号管理", "X", [this, alive, closeMenu]() {
            closeMenu([this, alive]() {
                if (alive->load()) {
                    openAccountModal();
                }
            });
        });
    }

    auto* divider = new brls::Box(brls::Axis::ROW);
    divider->setHeight(1.0f);
    if (compactMenu) {
        divider->setMargins(2.0f, 6.0f, 4.0f, 6.0f);
    } else {
        divider->setMargins(4.0f, 6.0f, 10.0f, 6.0f);
    }
    divider->setBackgroundColor(pal.hairline);
    panel->addView(divider);

    addItem(VectorIconKind::Refresh,
            pal.inkSecondary,
            "刷新在线游戏库",
#ifdef __SWITCH__
            "-",
#else
            "Select",
#endif
            [this, alive, closeMenu]() {
        closeMenu([this, alive]() {
            if (alive->load()) {
                refreshOnlineDataAsync(true);
            }
        });
    });

#if defined(__SWITCH__) || defined(__linux__)
    const updater::UpdateManifest* quickPending =
        m_gizletAvailableUpdate.has_value()
            ? &*m_gizletAvailableUpdate
            : (m_availableUpdate.has_value() ? &*m_availableUpdate : nullptr);
    const std::string updateHint = quickPending != nullptr
                                       ? ("新版本 v" + quickPending->version)
                                       : (std::string("v") + APP_VERSION);
    addItem(VectorIconKind::Download,
            quickPending != nullptr ? pal.accent : pal.inkSecondary,
            quickPending != nullptr ? "更新到最新版" : "检查程序更新",
            updateHint,
            [this, alive, closeMenu]() {
                closeMenu([this, alive]() {
                    if (!alive->load()) {
                        return;
                    }
                    if (m_gizletAvailableUpdate.has_value()) {
                        openGizletUpdateModal(*m_gizletAvailableUpdate);
                    } else if (m_availableUpdate.has_value()) {
                        openUpdateModal(*m_availableUpdate);
                    } else {
                        checkForUpdatesAsync(true);
                    }
                });
            });
#endif

    auto* clearCacheItem = addItem(VectorIconKind::Trash, pal.inkSecondary, "清除本地封面缓存", "清理", [this, alive, closeMenu]() {
        closeMenu([this, alive]() {
            if (!alive->load()) {
                return;
            }
            m_store.clearCoversCache();
            brls::Application::notify("已清除本地封面缓存");
            rebuildGameGrid();
        });
    });

#ifdef __SWITCH__
    addItem(VectorIconKind::HomeIcon, pal.inkSecondary, "安装到 Switch 桌面", "图标", [alive, closeMenu]() {
        closeMenu([alive]() {
            if (!alive->load()) {
                return;
            }
            const int rc = makeAppForwarder("LevelUp-NX", "LevelUp-Switch");
            if (rc == 0) {
                logInfo("[Forwarder] installed LevelUp-NX home menu forwarder");
                brls::Application::notify(
                    "已安装到 Switch 主界面（后续升级 NRO 无需重建），请返回桌面查看");
            } else {
                char buf[128];
                std::snprintf(
                    buf, sizeof(buf), "主界面安装失败 (0x%X)，需确认大气层签名补丁/sys-patch", rc);
                logWarn(std::string("[Forwarder] ") + buf);
                brls::Application::notify(buf);
            }
        });
    });
#endif
    (void)clearCacheItem;

    // 退出游戏：快捷菜单里的危险项（用户明确要求「退出」放菜单里，不在设置中心）。
    // 走 borealis 的 quit → mainLoop 返回 → main 里统一收尾，直接结束进程。
    auto* quitDivider = new brls::Box(brls::Axis::ROW);
    quitDivider->setHeight(1.0f);
    if (compactMenu) {
        quitDivider->setMargins(2.0f, 6.0f, 4.0f, 6.0f);
    } else {
        quitDivider->setMargins(4.0f, 6.0f, 10.0f, 6.0f);
    }
    quitDivider->setBackgroundColor(pal.hairline);
    panel->addView(quitDivider);

    auto* quitItem = addItem(VectorIconKind::Power, pal.dangerText, "退出游戏", "", [closeMenu]() {
        logInfo("[Lobby] 快捷菜单：用户选择退出游戏");
        closeMenu([]() { brls::Application::quit(); });
    }, true);
    quitItem->setMarginBottom(0.0f);

    backdrop->addView(panel);
    backdrop->addGestureRecognizer(new brls::TapGestureRecognizer(
        [panel, closeMenu](brls::TapGestureStatus status, brls::Sound*) {
            if (status.state == brls::GestureState::END &&
                !panel->getFrame().pointInside(status.position)) {
                closeMenu();
            }
        }));
    backdrop->registerAction(
        "关闭",
        brls::BUTTON_B,
        [closeMenu](brls::View*) {
            closeMenu();
            return true;
        },
        false,
        false,
        brls::SOUND_BACK);

    brls::Application::pushActivity(new TranslucentModalActivity(backdrop),
                                    brls::TransitionAnimation::NONE);
    brls::Application::giveFocus(settingsItem);
}

void LevelUpLobbyActivity::openPlayHistoryModal() {
    const LobbyPalette& pal = currentLobbyPalette(m_isDarkTheme);

    auto* backdrop = new brls::Box(brls::Axis::COLUMN);
    backdrop->setJustifyContent(brls::JustifyContent::CENTER);
    backdrop->setAlignItems(brls::AlignItems::CENTER);
    backdrop->setBackgroundColor(pal.modalBackdrop);

    const float cw =
        brls::Application::contentWidth > 0.0f ? brls::Application::contentWidth : 1280.0f;
    const float ch =
        brls::Application::contentHeight > 0.0f ? brls::Application::contentHeight : 720.0f;
    auto* panel = new StyledSurfaceBox(brls::Axis::COLUMN);
    panel->setWidth(std::min(760.0f, cw * 0.94f));
    panel->setHeight(std::min(620.0f, ch * 0.92f));
    panel->setPadding(24.0f);
    panel->setSurfaceRadius(20.0f);
    panel->setSurfaceColors(pal.modalBg, pal.modalBorder);
    panel->setSurfaceBorderWidth(1.0f);
    panel->setSurfaceShadow(
        true, pal.modalShadowInner, nvgRGBA(0, 0, 0, 0), 12.0f, 30.0f, 2.0f);
    panel->setAlignItems(brls::AlignItems::STRETCH);

    auto* headerRow = new brls::Box(brls::Axis::ROW);
    headerRow->setJustifyContent(brls::JustifyContent::SPACE_BETWEEN);
    headerRow->setAlignItems(brls::AlignItems::CENTER);
    headerRow->setMarginBottom(6.0f);

    auto* titleLeft = new brls::Box(brls::Axis::ROW);
    titleLeft->setAlignItems(brls::AlignItems::CENTER);
    auto* histIcon = new VectorIconView(VectorIconKind::Guide, 24.0f, pal.accent);
    histIcon->setMarginRight(10.0f);
    titleLeft->addView(histIcon);

    auto* title = new brls::Label();
    title->setText("游玩历史");
    title->setFontSize(22.5f);
    title->setTextColor(pal.inkPrimary);
    titleLeft->addView(title);
    headerRow->addView(titleLeft);

    auto* escPill = new StyledSurfaceBox(brls::Axis::ROW);
    escPill->setPadding(4.0f, 10.0f, 4.0f, 10.0f);
    escPill->setSurfaceRadius(10.0f);
    escPill->setSurfaceColors(pal.modalSurface, pal.hairline);
    escPill->setSurfaceBorderWidth(1.0f);
    auto* escLbl = new brls::Label();
#ifdef __SWITCH__
    escLbl->setText("按 B 返回");
#else
    escLbl->setText("Esc / B 返回");
#endif
    escLbl->setFontSize(12.5f);
    escLbl->setTextColor(pal.inkSecondary);
    escPill->addView(escLbl);
    headerRow->addView(escPill);
    panel->addView(headerRow);

    auto* subtitle = new brls::Label();
    subtitle->setText("最近游玩的游戏、云端累计游玩时长与上次游玩时间（点击可进入详情）");
    subtitle->setFontSize(13.5f);
    subtitle->setTextColor(pal.inkSecondary);
    subtitle->setMarginBottom(12.0f);
    panel->addView(subtitle);

    auto* scroll = new AppleScrollingFrame(m_isDarkTheme);
    scroll->setGrow(1.0f);
    scroll->setScrollingBehavior(brls::ScrollingBehavior::CENTERED);
    scroll->setEdgeFade(true, pal.modalBg);

    auto* list = new brls::Box(brls::Axis::COLUMN);
    list->setHeight(brls::View::AUTO);
    list->setPadding(4.0f, 12.0f, 6.0f, 12.0f);
    list->setAlignItems(brls::AlignItems::STRETCH);

    std::shared_ptr<std::atomic<bool>> alive = m_alive;
    auto modalOpen = std::make_shared<std::atomic<bool>>(true);
    auto closeModal = [modalOpen](std::function<void()> afterClose = nullptr) {
        if (modalOpen->exchange(false)) {
            brls::sync([after = std::move(afterClose)]() {
                brls::Application::popActivity(brls::TransitionAnimation::NONE);
                if (after) {
                    after();
                }
            });
        }
    };

    std::unordered_map<std::string, const GameEntry*> byId;
    byId.reserve(m_library.games.size());
    for (const auto& g : m_library.games) {
        byId[g.gameId] = &g;
    }

    struct PendingHistoryRow {
        std::string gameId;
        brls::Label* playTimeLbl = nullptr;
        brls::Label* lastPlayLbl = nullptr;
    };
    std::vector<PendingHistoryRow> pendingFetch;

    const bool canFetchRemote = !m_cfg.cred.sessionKey.empty() && isNetworkReady();
    brls::View* firstFocusView = nullptr;

    size_t shownCount = 0;
    for (const auto& r : m_recent) {
        if (shownCount >= 30) {
            break;
        }
        auto it = byId.find(r.gameId);
        if (it == byId.end()) {
            continue;
        }
        const GameEntry& game = *it->second;
        ++shownCount;

        auto* row = new StyledSurfaceBox(brls::Axis::ROW);
        row->setPadding(10.0f, 14.0f, 10.0f, 14.0f);
        row->setMarginBottom(10.0f);
        row->setSurfaceRadius(14.0f);
        row->setSurfaceColors(pal.modalSurface, pal.hairline, pal.cardBorderFocused);
        row->setFocusBackgroundColor(pal.isDark ? nvgRGB(54, 58, 69) : nvgRGB(255, 255, 255));
        row->setSurfaceBorderWidth(1.0f);
        row->setAlignItems(brls::AlignItems::CENTER);
        row->setFocusable(true);
        row->setHideHighlight(true);
        row->setFocusElevation(true, 0.0f, 1.0f, 1.35f, nvgRGBA(0, 0, 0, 0));

        auto* thumbFrame = new brls::Box(brls::Axis::COLUMN);
        thumbFrame->setDimensions(64.0f, 86.0f);
        thumbFrame->setShrink(0.0f);
        thumbFrame->setMarginRight(16.0f);
        thumbFrame->setBackgroundColor(pal.cardCoverPh);
        thumbFrame->setCornerRadius(10.0f);
        thumbFrame->setClipsToBounds(true);

        auto* thumb = new brls::Image();
        thumb->setDimensions(64.0f, 86.0f);
        thumb->setScalingType(brls::ImageScalingType::FILL);
        thumb->setCornerRadius(10.0f);
        std::vector<uint8_t> coverBytes;
        if (m_store.loadCoverBytes(game.gameId, coverBytes) && coverBytes.size() > 16) {
            std::vector<uint8_t> rgba;
            int imgW = 0;
            int imgH = 0;
            if (decodeDownscaleToRgba(coverBytes.data(), coverBytes.size(), 128, 172, rgba, imgW, imgH)) {
                applyRgbaTexture(thumb, rgba, imgW, imgH);
            }
        }
        thumbFrame->addView(thumb);
        row->addView(thumbFrame);

        auto* info = new brls::Box(brls::Axis::COLUMN);
        info->setGrow(1.0f);
        info->setJustifyContent(brls::JustifyContent::CENTER);

        auto* gTitle = new brls::Label();
        gTitle->setText(game.name.empty() ? game.fullName : game.name);
        gTitle->setFontSize(18.0f);
        gTitle->setSingleLine(true);
        gTitle->setTextColor(pal.inkPrimary);
        gTitle->setMarginBottom(6.0f);
        info->addView(gTitle);

        const auto cachedIt = m_detailCache.find(game.gameId);
        const bool hasCached = (cachedIt != m_detailCache.end());

        auto* playTimeLbl = new brls::Label();
        if (hasCached) {
            playTimeLbl->setText("累计游玩：" + formatPlayedDuration(cachedIt->second.playedDuration));
        } else if (canFetchRemote) {
            playTimeLbl->setText("累计游玩：同步中...");
        } else {
            playTimeLbl->setText("累计游玩：暂无记录");
        }
        playTimeLbl->setFontSize(14.0f);
        playTimeLbl->setSingleLine(true);
        playTimeLbl->setTextColor(pal.inkSecondary);
        playTimeLbl->setMarginBottom(3.0f);
        info->addView(playTimeLbl);

        auto* lastPlayLbl = new brls::Label();
        if (hasCached) {
            lastPlayLbl->setText(
                "上次游玩：" +
                (cachedIt->second.lastPlayTime.empty() ? std::string("无") : cachedIt->second.lastPlayTime));
        } else if (canFetchRemote) {
            lastPlayLbl->setText("上次游玩：同步中...");
        } else {
            lastPlayLbl->setText("上次游玩：无");
        }
        lastPlayLbl->setFontSize(13.5f);
        lastPlayLbl->setSingleLine(true);
        lastPlayLbl->setTextColor(pal.inkTertiary);
        info->addView(lastPlayLbl);

        row->addView(info);

        if (!hasCached && canFetchRemote) {
            pendingFetch.push_back({game.gameId, playTimeLbl, lastPlayLbl});
        }

        row->registerClickAction([this, alive, closeModal, game](brls::View*) {
            closeModal([this, alive, game]() {
                if (alive->load()) {
                    openGameDetailModal(game);
                }
            });
            return true;
        });
        row->addGestureRecognizer(new brls::TapGestureRecognizer(row));
        list->addView(row);

        if (!firstFocusView) {
            firstFocusView = row;
        }
    }

    if (shownCount == 0) {
        auto* emptyBox = new brls::Box(brls::Axis::COLUMN);
        emptyBox->setHeight(240.0f);
        emptyBox->setJustifyContent(brls::JustifyContent::CENTER);
        emptyBox->setAlignItems(brls::AlignItems::CENTER);
        auto* emptyLbl = new brls::Label();
        emptyLbl->setText(m_cfg.cred.sessionKey.empty()
                              ? "请先登录后查看云端游玩历史"
                              : "暂无最近游玩记录，启动游戏后将自动同步");
        emptyLbl->setFontSize(16.0f);
        emptyLbl->setTextColor(pal.inkSecondary);
        emptyBox->addView(emptyLbl);
        list->addView(emptyBox);
    }

    scroll->setContentView(list);
    panel->addView(scroll);

    auto* bottomRow = new brls::Box(brls::Axis::ROW);
    bottomRow->setMarginTop(12.0f);
    bottomRow->setJustifyContent(brls::JustifyContent::FLEX_END);
    auto* closeBtn = new ApplePillButton("返回 (B)", AppleButtonTone::Secondary, pal, 42.0f, 12.0f);
    closeBtn->setMinWidth(140.0f);
    closeBtn->registerClickAction([closeModal](brls::View*) {
        closeModal();
        return true;
    });
    bottomRow->addView(closeBtn);
    panel->addView(bottomRow);

    backdrop->addView(panel);
    backdrop->registerAction(
        "返回",
        brls::BUTTON_B,
        [closeModal](brls::View*) {
            closeModal();
            return true;
        },
        false,
        false,
        brls::SOUND_BACK);

    brls::Application::pushActivity(new TranslucentModalActivity(backdrop),
                                    brls::TransitionAnimation::NONE);
    brls::Application::giveFocus(firstFocusView ? firstFocusView : static_cast<brls::View*>(closeBtn));

    if (!pendingFetch.empty() && canFetchRemote) {
        if (m_historyThread.joinable()) {
            m_historyThread.join();
        }
        const std::string deviceId = m_cfg.deviceId;
        const api::Credentials cred = m_cfg.cred;
        m_historyThread = std::thread([this, alive, modalOpen, deviceId, cred, pending = std::move(pendingFetch)]() {
            api::Client client(deviceId, cred);
            for (const auto& item : pending) {
                if (!alive->load() || !modalOpen->load() || m_lobbyCancel.load()) {
                    break;
                }
                api::GameDetailInfo detail;
                std::string err;
                const bool ok = client.getGameDetailFull(item.gameId, detail, &err, &m_lobbyCancel);
                brls::sync([this, alive, modalOpen, ok, item, detail = std::move(detail)]() {
                    if (!alive->load()) {
                        return;
                    }
                    if (ok) {
                        m_detailCache[item.gameId] = detail;
                    }
                    if (!modalOpen->load()) {
                        return;
                    }
                    if (ok) {
                        item.playTimeLbl->setText("累计游玩：" + formatPlayedDuration(detail.playedDuration));
                        item.lastPlayLbl->setText(
                            "上次游玩：" +
                            (detail.lastPlayTime.empty() ? std::string("无") : detail.lastPlayTime));
                    } else {
                        item.playTimeLbl->setText("累计游玩：暂无记录");
                        item.lastPlayLbl->setText("上次游玩：无");
                    }
                });
            }
        });
    }
}

void LevelUpLobbyActivity::openControlsGuideModal() {
    const LobbyPalette& pal = currentLobbyPalette(m_isDarkTheme);

    auto* backdrop = new brls::Box(brls::Axis::COLUMN);
    backdrop->setJustifyContent(brls::JustifyContent::CENTER);
    backdrop->setAlignItems(brls::AlignItems::CENTER);
    backdrop->setBackgroundColor(pal.modalBackdrop);

    const float cw =
        brls::Application::contentWidth > 0.0f ? brls::Application::contentWidth : 1280.0f;
    const float ch =
        brls::Application::contentHeight > 0.0f ? brls::Application::contentHeight : 720.0f;
    const float panelW = std::min(800.0f, cw * 0.94f);
    auto* panel = new StyledSurfaceBox(brls::Axis::COLUMN);
    panel->setWidth(panelW);
    panel->setHeight(std::min(616.0f, ch * 0.92f));
    panel->setPadding(24.0f);
    panel->setSurfaceRadius(20.0f);
    panel->setSurfaceColors(pal.modalBg, pal.modalBorder);
    panel->setSurfaceBorderWidth(1.0f);
    panel->setSurfaceShadow(
        true, pal.modalShadowInner, nvgRGBA(0, 0, 0, 0), 12.0f, 32.0f, 2.0f);
    panel->setAlignItems(brls::AlignItems::STRETCH);

    auto* headerRow = new brls::Box(brls::Axis::ROW);
    headerRow->setJustifyContent(brls::JustifyContent::SPACE_BETWEEN);
    headerRow->setAlignItems(brls::AlignItems::CENTER);
    headerRow->setMarginBottom(6.0f);

    auto* titleLeft = new brls::Box(brls::Axis::ROW);
    titleLeft->setAlignItems(brls::AlignItems::CENTER);
    auto* guideIcon = new VectorIconView(VectorIconKind::Guide, 24.0f, pal.accent);
    guideIcon->setMarginRight(10.0f);
    titleLeft->addView(guideIcon);

    auto* title = new brls::Label();
    title->setText("操作说明");
    title->setFontSize(23.0f);
    title->setTextColor(pal.inkPrimary);
    titleLeft->addView(title);
    headerRow->addView(titleLeft);

    auto* escPill = new StyledSurfaceBox(brls::Axis::ROW);
    escPill->setPadding(4.0f, 10.0f, 4.0f, 10.0f);
    escPill->setSurfaceRadius(10.0f);
    escPill->setSurfaceColors(pal.modalSurface, pal.hairline);
    escPill->setSurfaceBorderWidth(1.0f);
    auto* escLbl = new brls::Label();
#ifdef __SWITCH__
    escLbl->setText("按 B 返回");
#else
    escLbl->setText("Esc / B 返回");
#endif
    escLbl->setFontSize(12.5f);
    escLbl->setTextColor(pal.inkSecondary);
    escPill->addView(escLbl);
    headerRow->addView(escPill);
    panel->addView(headerRow);

    auto* subtitle = new brls::Label();
#ifdef __SWITCH__
    subtitle->setText("大厅导航、云游戏手柄按键组合、虚拟键盘与触屏鼠标模式的完整操作指引");
#else
    subtitle->setText("大厅导航、游戏内键盘快捷键与云游戏手柄/键鼠操作指引");
#endif
    subtitle->setFontSize(13.5f);
    subtitle->setSingleLine(false);
    subtitle->setTextColor(pal.inkSecondary);
    subtitle->setMarginBottom(12.0f);
    panel->addView(subtitle);

    auto* scroll = new AppleScrollingFrame(m_isDarkTheme);
    scroll->setGrow(1.0f);
    scroll->setScrollingBehavior(brls::ScrollingBehavior::CENTERED);
    scroll->setEdgeFade(true, pal.modalBg);

    auto* list = new brls::Box(brls::Axis::COLUMN);
    list->setHeight(brls::View::AUTO);
    list->setPadding(4.0f, 12.0f, 6.0f, 12.0f);
    list->setAlignItems(brls::AlignItems::STRETCH);

    struct GuideEntry {
        const char* keyText;
        const char* descText;
    };

    brls::View* firstFocusRow = nullptr;

    auto addSection = [&](const std::string& secTitle, const std::vector<GuideEntry>& entries) {
        auto* secHeader = new brls::Label();
        secHeader->setText(secTitle);
        secHeader->setFontSize(15.0f);
        secHeader->setTextColor(pal.accentText);
        secHeader->setMargins(4.0f, 4.0f, 6.0f, 4.0f);
        list->addView(secHeader);

        auto* card = new StyledSurfaceBox(brls::Axis::COLUMN);
        card->setPadding(6.0f, 12.0f, 6.0f, 12.0f);
        card->setMarginBottom(14.0f);
        card->setSurfaceRadius(14.0f);
        card->setSurfaceColors(pal.modalSurface, pal.hairline);
        card->setSurfaceBorderWidth(1.0f);
        card->setAlignItems(brls::AlignItems::STRETCH);

        for (size_t i = 0; i < entries.size(); ++i) {
            auto* row = new StyledSurfaceBox(brls::Axis::ROW);
            row->setPadding(8.0f, 8.0f, 8.0f, 8.0f);
            row->setMarginBottom(i + 1 < entries.size() ? 4.0f : 0.0f);
            row->setAlignItems(brls::AlignItems::CENTER);
            row->setSurfaceRadius(10.0f);
            row->setSurfaceColors(nvgRGBA(0, 0, 0, 0), nvgRGBA(0, 0, 0, 0), pal.cardBorderFocused);
            row->setFocusBackgroundColor(pal.isDark ? nvgRGB(54, 58, 69) : nvgRGB(255, 255, 255));
            row->setSurfaceBorderWidth(1.0f);
            row->setFocusable(true);
            row->setHideHighlight(true);
            // 这里不启用 elevation 渐变动画：滚动/换行时那 0.11s 的焦点高亮渐变会留下
            // 一条白色拖影，看起来像「有个阴影跟着上一行」，改成即时高亮。
            if (i > 0) {
                row->setLineTop(1.0f);
                row->setLineColor(pal.hairline);
            }

            auto* keyCap = new StyledSurfaceBox(brls::Axis::ROW);
            const float keyCapW = std::clamp(panelW * 0.30f, 150.0f, 244.0f);
            keyCap->setWidth(keyCapW);
            keyCap->setShrink(0.0f);
            keyCap->setPadding(5.0f, 10.0f, 5.0f, 10.0f);
            keyCap->setMarginRight(14.0f);
            keyCap->setJustifyContent(brls::JustifyContent::CENTER);
            keyCap->setAlignItems(brls::AlignItems::CENTER);
            keyCap->setSurfaceRadius(8.0f);
            keyCap->setSurfaceColors(pal.cardBg, pal.surfacePillBorder);
            keyCap->setSurfaceBorderWidth(1.0f);

            auto* keyLbl = new brls::Label();
            keyLbl->setText(entries[i].keyText);
            keyLbl->setFontSize(13.0f);
            // 单行显示：按键列只放短按键串，长解释统一放描述列，避免换行把胶囊撑破。
            keyLbl->setSingleLine(true);
            keyLbl->setMaxWidth(keyCapW - 20.0f);
            keyLbl->setHorizontalAlign(brls::HorizontalAlign::CENTER);
            keyLbl->setTextColor(pal.accentText);
            keyCap->addView(keyLbl);
            row->addView(keyCap);

            auto* descLbl = new brls::Label();
            descLbl->setText(entries[i].descText);
            descLbl->setFontSize(14.0f);
            descLbl->setSingleLine(false);
            descLbl->setGrow(1.0f);
            descLbl->setTextColor(pal.inkPrimary);
            row->addView(descLbl);

            if (!firstFocusRow) {
                firstFocusRow = row;
            }
            card->addView(row);
        }

        list->addView(card);
    };

#ifdef __SWITCH__
    addSection("一 · 大厅操作",
               {
                   {"摇杆 / 方向键", "移动焦点选择游戏卡片、搜索框、账号胶囊或菜单按钮"},
                   {"A / 触屏", "打开所选游戏详情页并启动云游戏"},
                   {"B", "关闭当前弹窗或返回上一级界面"},
                   {"Y / 搜索框", "呼出系统输入法搜索游戏（支持中文名 / 英文名 / 拼音关键字）"},
                   {"X / 账号胶囊", "未登录时打开微信/App 扫码登录；已登录时查看 VIP / HP / MP 时长与切换/登出"},
                   {"L / R", "切换上一分类 / 下一分类（全部、最近及各游戏分区），也可直接点分类标签"},
                   {"ZL / ZR", "切换到上一页 / 下一页游戏列表，也可点翻页按钮"},
                   {"+ / 菜单", "按 + 直达设置中心；点击右上角「菜单」可打开快捷菜单"},
                   {"-", "有搜索关键字时一键清空搜索；无搜索时刷新在线游戏库与账号状态"},
               });

    addSection("二 · 游戏中手柄与串流菜单",
               {
                   {"长按 - + +", "长按约 0.4 秒呼出游戏内「串流菜单」（继续游戏、性能 HUD、强制刷新关键帧、HD震动、按键布局、触屏鼠标、退出云游戏）"},
                   {"L + R + - + +", "同时按下无需等待，立即呼出游戏内「串流菜单」"},
                   {"B（连接中）", "在画面尚未进入游戏前，随时取消当前云游戏连接并返回大厅"},
                   {"摇杆 / L3 / R3", "完整透传双摇杆、按下摇杆与十字键；设置内可开启「反转摇杆 Y 轴」"},
                   {"ABXY / 肩键", "映射标准动作键与 L / R / ZL / ZR / + / -；可在设置或串流菜单切换 Switch 原生或 Xbox（A-B / X-Y 互换）布局"},
                   {"陀螺仪", "支持在设置中心开启（关闭 / 仅按住 ZL 开启 / 常开），可选输出到右摇杆或相对鼠标，并调节灵敏度与 Y 轴反转"},
                   {"手柄合并", "掌机 Joy-Con 与 1P 无线 Pro / Joy-Con 自动合并生效；支持 HD 震动开关与 0%–100% 强度调节"},
               });

    addSection("三 · 游戏中触屏悬浮按钮与鼠标模式",
               {
                   {"轻触屏幕", "在左上角显示「虚拟键盘」、右上角显示「鼠标模式」半透明悬浮按钮（无触屏操作 3 秒自动淡出）"},
                   {"左上角悬浮键", "呼出 Switch 系统输入法，输入的文本直接发送到云端游戏"},
                   {"右上角悬浮键", "点击循环切换：点击模式 → 触控板模式 → 鼠标锁定（也可在设置与串流菜单切换）"},
                   {"点击模式", "（默认）触屏绝对坐标直点：触摸位置即移动指针并触发左键按住/拖拽，适合点选菜单"},
                   {"触控板模式", "单指滑动相对移动指针；单指轻点左键；双指轻点右键；双指上下滑动触发鼠标滚轮"},
                   {"鼠标锁定", "屏蔽触屏向游戏发送鼠标输入，仅保留悬浮按钮响应，防止掌机游玩时误触屏幕"},
               });
#else
    addSection("一 · 大厅操作（键盘 / 鼠标 / 手柄）",
               {
                   {"方向键 / 鼠标", "移动焦点或点击选择游戏卡片、搜索框、账号胶囊、分类标签与菜单按钮"},
                   {"Enter / A / 左键", "打开所选游戏详情页；详情页内再按一次启动云游戏"},
                   {"Esc / B", "关闭当前弹窗或返回上一级界面"},
                   {"搜索框 / Y", "打开内置虚拟键盘搜索游戏（支持中文名 / 英文名 / 拼音首字母）"},
                   {"账号胶囊 / X", "未登录时打开扫码登录；已登录时查看账号信息、时长与登出"},
                   {"LB / RB 或点标签", "切换上一分类 / 下一分类（分类栏可横向滚动）"},
                   {"LT / RT 或点翻页", "切换到上一页 / 下一页游戏列表"},
                   {"菜单 / Start", "打开快捷菜单（设置中心、游玩历史、操作说明、刷新游戏库、检查更新、退出程序）"},
                   {"Select", "有搜索关键字时清空搜索；无搜索时刷新在线游戏库与账号状态"},
                   {"设置 · 界面缩放", "自动（推荐）或 75%～200% 手动调整界面大小；串流分辨率可选自动 / 720p / 1080p"},
               });

    addSection("二 · 游戏中键盘快捷键（桌面端）",
               {
                   {"+ / -", "调节云游戏音量：每次 +5% / -5%（主键盘 =/+、- 与小键盘 +/- 均可），画面底部提示当前音量，按键不再转发给云端游戏"},
                   {"F9", "呼出游戏内「串流菜单」（继续游戏、性能 HUD、刷新关键帧、虚拟键盘、手柄震动、触屏鼠标、退出云游戏）"},
                   {"Ctrl+Alt+Shift+P", "同 F9，呼出游戏内「串流菜单」"},
                   {"F10", "开关左上角性能 HUD（分辨率 / 帧率 / 码率 / RTT / 解码耗时 / 丢包）"},
                   {"F11", "切换全屏 / 窗口显示"},
                   {"Alt+Enter", "同 F11，切换全屏 / 窗口显示"},
                   {"F8", "锁定 / 释放鼠标（锁定时鼠标移动与点击转发给云游戏，释放后回到本机窗口）"},
                   {"Ctrl+Alt+Shift+Q", "安全退出当前云游戏并释放云端实例，返回大厅"},
                   {"B / Esc（连接中）", "画面尚未进入游戏前，随时取消当前连接并返回大厅"},
                   {"键鼠透传", "进入游戏后鼠标与键盘按键直接透传给云端游戏（+ / - 已改为本地调节音量）"},
               });

    addSection("三 · 游戏中手柄与串流菜单",
               {
                   {"长按 Select+Start", "长按约 0.4 秒呼出游戏内「串流菜单」"},
                   {"LB+RB+Select+Start", "同时按下立即呼出「串流菜单」，无需等待"},
                   {"ABXY / 双摇杆", "完整透传 1P / 2P 手柄按键、双摇杆、线性扳机与十字键；设置中可开关震动、调节强度与反转摇杆 Y 轴"},
                   {"左上角悬浮键", "点击屏幕后出现「虚拟键盘」悬浮按钮，呼出游戏内虚拟键盘"},
                   {"右上角悬浮键", "点击屏幕后出现「鼠标模式」悬浮按钮，循环切换：点击模式 → 触控板模式 → 鼠标锁定"},
                   {"点击模式", "触屏绝对坐标直点：触摸位置即移动指针并触发左键按住 / 拖拽，适合点选菜单"},
                   {"触控板模式", "单指滑动相对移动指针；单指轻点左键；双指轻点右键；双指上下滑动触发鼠标滚轮"},
                   {"鼠标锁定", "屏蔽触屏向游戏发送鼠标输入，仅保留悬浮按钮响应，防止误触屏幕"},
               });
#endif

    scroll->setContentView(list);
    panel->addView(scroll);

    auto closed = std::make_shared<std::atomic<bool>>(false);
    auto closeModal = [closed]() {
        if (!closed->exchange(true)) {
            brls::sync([]() {
                brls::Application::popActivity(brls::TransitionAnimation::NONE);
            });
        }
    };

    auto* bottomRow = new brls::Box(brls::Axis::ROW);
    bottomRow->setMarginTop(12.0f);
    bottomRow->setJustifyContent(brls::JustifyContent::SPACE_BETWEEN);
    bottomRow->setAlignItems(brls::AlignItems::CENTER);

    auto* scrollHint = new brls::Label();
    scrollHint->setText("方向键 / 摇杆上下滚动浏览 · 触屏可上下滑动");
    scrollHint->setFontSize(13.0f);
    scrollHint->setTextColor(pal.inkTertiary);
    bottomRow->addView(scrollHint);

#ifdef __SWITCH__
    auto* closeBtn = new ApplePillButton("知道了 (B 返回)", AppleButtonTone::Primary, pal, 42.0f, 12.0f);
#else
    auto* closeBtn = new ApplePillButton("知道了 (B / Esc)", AppleButtonTone::Primary, pal, 42.0f, 12.0f);
#endif
    closeBtn->setMinWidth(168.0f);
    closeBtn->registerClickAction([closeModal](brls::View*) {
        closeModal();
        return true;
    });
    bottomRow->addView(closeBtn);
    panel->addView(bottomRow);

    backdrop->addView(panel);
    backdrop->registerAction(
        "返回",
        brls::BUTTON_B,
        [closeModal](brls::View*) {
            closeModal();
            return true;
        },
        false,
        false,
        brls::SOUND_BACK);

    brls::Application::pushActivity(new TranslucentModalActivity(backdrop),
                                    brls::TransitionAnimation::NONE);
    brls::Application::giveFocus(firstFocusRow ? firstFocusRow : static_cast<brls::View*>(closeBtn));
}

void LevelUpLobbyActivity::openSettingsModal() {
    const LobbyPalette& pal = currentLobbyPalette(m_isDarkTheme);

    auto* backdrop = new brls::Box(brls::Axis::COLUMN);
    backdrop->setJustifyContent(brls::JustifyContent::CENTER);
    backdrop->setAlignItems(brls::AlignItems::CENTER);
    backdrop->setBackgroundColor(pal.modalBackdrop);

    const float cw =
        brls::Application::contentWidth > 0.0f ? brls::Application::contentWidth : 1280.0f;
    const float ch =
        brls::Application::contentHeight > 0.0f ? brls::Application::contentHeight : 720.0f;
    auto* panel = new StyledSurfaceBox(brls::Axis::COLUMN);
    panel->setWidth(std::min(700.0f, cw * 0.94f));
    panel->setHeight(std::min(620.0f, ch * 0.92f));
    panel->setPadding(24.0f);
    panel->setSurfaceRadius(20.0f);
    panel->setSurfaceColors(pal.modalBg, pal.modalBorder);
    panel->setSurfaceBorderWidth(1.0f);
    panel->setSurfaceShadow(
        true, pal.modalShadowInner, nvgRGBA(0, 0, 0, 0), 12.0f, 30.0f, 2.0f);
    panel->setAlignItems(brls::AlignItems::STRETCH);

    auto* titleRow = new brls::Box(brls::Axis::ROW);
    titleRow->setJustifyContent(brls::JustifyContent::SPACE_BETWEEN);
    titleRow->setAlignItems(brls::AlignItems::CENTER);
    titleRow->setMarginBottom(12.0f);

    auto* titleLeft = new brls::Box(brls::Axis::ROW);
    titleLeft->setAlignItems(brls::AlignItems::CENTER);
    auto* setIcon = new VectorIconView(VectorIconKind::Settings, 22.0f, pal.accent);
    setIcon->setMarginRight(10.0f);
    titleLeft->addView(setIcon);

    auto* title = new brls::Label();
#ifdef __SWITCH__
    title->setText("LevelUp-NX 设置");
#else
    title->setText("LevelUP 设置");
#endif
    title->setFontSize(22.0f);
    title->setTextColor(pal.inkPrimary);
    titleLeft->addView(title);
    titleRow->addView(titleLeft);

    auto* verPill = new StyledSurfaceBox(brls::Axis::ROW);
    verPill->setPadding(4.0f, 10.0f, 4.0f, 10.0f);
    verPill->setSurfaceRadius(10.0f);
    verPill->setSurfaceColors(pal.accentSoftBg, nvgRGBA(0, 0, 0, 0));
    verPill->setSurfaceBorderWidth(0.0f);
    auto* verLbl = new brls::Label();
    verLbl->setText(std::string("v") + APP_VERSION);
    verLbl->setFontSize(12.5f);
    verLbl->setTextColor(pal.accentText);
    verPill->addView(verLbl);
    titleRow->addView(verPill);
    panel->addView(titleRow);

    auto* scroll = new AppleScrollingFrame(m_isDarkTheme);
    scroll->setGrow(1.0f);
    scroll->setScrollingBehavior(brls::ScrollingBehavior::CENTERED);
    scroll->setEdgeFade(true, pal.modalBg);

    auto* list = new brls::Box(brls::Axis::COLUMN);
    list->setHeight(brls::View::AUTO);
    list->setPadding(6.0f, 12.0f, 8.0f, 12.0f);
    list->setAlignItems(brls::AlignItems::STRETCH);

    std::shared_ptr<std::atomic<bool>> alive = m_alive;
    auto closed = std::make_shared<std::atomic<bool>>(false);
    auto closeModal = [closed](std::function<void()> afterClose = nullptr) {
        if (!closed->exchange(true)) {
            brls::sync([after = std::move(afterClose)]() {
                brls::Application::popActivity(brls::TransitionAnimation::NONE);
                if (after) {
                    after();
                }
            });
        }
    };

    auto addSectionTitle = [&](const char* heading, float topMargin) {
        auto* lbl = new brls::Label();
        lbl->setText(heading);
        lbl->setFontSize(12.5f);
        lbl->setTextColor(pal.inkTertiary);
        lbl->setMargins(topMargin, 4.0f, 6.0f, 6.0f);
        list->addView(lbl);
    };

    brls::View* initialFocus = nullptr;

#ifdef __SWITCH__
    addSectionTitle("系统与更新", 2.0f);

    auto* autoUpdateCell = new AppleToggleRow(
        "启动时自动检查更新",
        m_cfg.autoCheckUpdate,
        pal,
        [this](bool on) {
            m_cfg.autoCheckUpdate = on;
            m_store.saveConfig(m_cfg);
        });
    list->addView(autoUpdateCell);
    initialFocus = autoUpdateCell;
#else
    addSectionTitle("显示与界面", 2.0f);

    static constexpr int kUiScaleValues[] = {0, 75, 85, 100, 115, 125, 150, 175, 200};
    const int curScalePct = normalizeUiScalePercent(m_cfg.uiScalePercent);
    int scaleIdx = 0;
    for (int i = 0; i < 9; ++i) {
        if (kUiScaleValues[i] == curScalePct) {
            scaleIdx = i;
            break;
        }
    }
    auto* scaleCell = new AppleSelectorRow(
        "界面缩放",
        {"自动 (推荐)", "75%", "85%", "100%", "115%", "125%", "150%", "175%", "200%"},
        scaleIdx,
        pal,
        [this, alive, closed, panel](int idx) {
            const int safeIdx = std::clamp(idx, 0, 8);
            const int pct = kUiScaleValues[safeIdx];
            m_cfg.uiScalePercent = pct;
            m_store.saveConfig(m_cfg);
            m_needsGridRebuild = true;
            brls::sync([this, alive, closed, panel, pct]() {
                if (!alive->load()) {
                    return;
                }
                brls::Application::setUiScalePercent(pct);
                applyResponsiveLayout();
                updateHeaderUi();
                if (!closed->load() && panel) {
                    const float ncw = brls::Application::contentWidth > 0.0f
                                          ? brls::Application::contentWidth
                                          : 1280.0f;
                    const float nch = brls::Application::contentHeight > 0.0f
                                          ? brls::Application::contentHeight
                                          : 720.0f;
                    panel->setWidth(std::min(700.0f, ncw * 0.94f));
                    panel->setHeight(std::min(620.0f, nch * 0.92f));
                    panel->invalidate();
                }
            });
        });
    list->addView(scaleCell);
    initialFocus = scaleCell;

#if !defined(__ANDROID__)
    auto* fullscreenCell = new AppleToggleRow(
        "全屏显示",
        VideoContext::FULLSCREEN,
        pal,
        [alive](bool on) {
            brls::sync([alive, on]() {
                if (!alive->load()) {
                    return;
                }
                if (auto* plat = brls::Application::getPlatform()) {
                    if (auto* vc = plat->getVideoContext()) {
                        vc->fullScreen(on);
                    }
                }
            });
        });
    list->addView(fullscreenCell);
#endif
#endif

    addSectionTitle("画面与音频", 10.0f);

#ifdef __SWITCH__
    const int resIdx =
        normalizeHandheldResolution(m_cfg.handheldResolution) == AppConfig::kHandheldRes1080 ? 1 : 0;
    auto* resCell = new AppleSelectorRow(
        "掌机分辨率 (底座固定1080p)",
        {"720p (省流量 6M/s)", "1080p (默认，12M/s超采样)"},
        resIdx,
        pal,
        [this](int idx) {
            m_cfg.handheldResolution =
                (idx == 1) ? AppConfig::kHandheldRes1080 : AppConfig::kHandheldRes720;
            m_store.saveConfig(m_cfg);
            updateHeaderUi();
        });
#else
    // 桌面 / Android 三档：默认「自动」——按设备实际分辨率向云端申请实例，
    // 640×480、800×600、1366×768 这类非标准分辨率都照实报，不再一律拉到 720p/1080p。
    const int resIdx = normalizeHandheldResolution(m_cfg.handheldResolution) ==
                               AppConfig::kHandheldRes720
                           ? 1
                           : (normalizeHandheldResolution(m_cfg.handheldResolution) ==
                                      AppConfig::kHandheldRes1080
                                  ? 2
                                  : 0);
    auto* resCell = new AppleSelectorRow(
        "串流分辨率",
        {"自动 (按设备分辨率)", "720p (省流量)", "1080p (高清)"},
        resIdx,
        pal,
        [this](int idx) {
            m_cfg.handheldResolution = (idx == 2) ? AppConfig::kHandheldRes1080
                                      : (idx == 1) ? AppConfig::kHandheldRes720
                                                   : AppConfig::kHandheldResAuto;
            m_store.saveConfig(m_cfg);
            updateHeaderUi();
        });
#endif
    list->addView(resCell);
    if (!initialFocus) {
        initialFocus = resCell;
    }

    if (m_qMenuUnlocked) {
        // 自动档下画质档位跟着「实际会申请的编码高度」走，而不是跟着设置里的枚举值。
        const auto [tw, th] = resolveTargetResolution(false,
                                                     m_cfg.handheldResolution,
                                                     brls::Application::windowWidth,
                                                     brls::Application::windowHeight);
        (void)tw;
        const int effLevel = resolveEffectiveVideoLevel(th, m_cfg.videoLevelOverride);
        const int qIdx = (effLevel == 3) ? 1 : 0;
        auto* qCell = new AppleSelectorRow(
            "画质设置",
            {"2", "3"},
            qIdx,
            pal,
            [this](int idx) {
                m_cfg.videoLevelOverride = (idx == 1) ? 3 : 2;
                m_store.saveConfig(m_cfg);
            });
        list->addView(qCell);
    }

    auto* volCell = new AppleSliderRow(
        "串流音频音量",
        0,
        100,
        5,
        std::clamp(m_cfg.audioVolume, 0, 100),
        "%",
        pal,
        [this](int val) {
            m_cfg.audioVolume = std::clamp(val, 0, 100);
            m_store.saveConfig(m_cfg);
        });
    list->addView(volCell);

    auto* uiSoundCell = new AppleToggleRow(
#ifdef __SWITCH__
        "界面音效 (Switch 系统音)",
#else
        "界面音效",
#endif
        m_cfg.uiSoundEnabled,
        pal,
        [this](bool on) {
            m_cfg.uiSoundEnabled = on;
            m_store.saveConfig(m_cfg);
            levelup::feedback::applyConfig(
                m_cfg.uiSoundEnabled, m_cfg.uiHapticEnabled, m_cfg.rumbleEnabled, m_cfg.rumbleStrength);
        });
    list->addView(uiSoundCell);

    auto* hudCell = new AppleToggleRow(
        "默认显示性能 HUD",
        m_cfg.showStatsHud,
        pal,
        [this](bool on) {
            m_cfg.showStatsHud = on;
            m_store.saveConfig(m_cfg);
        });
    list->addView(hudCell);

#ifdef __SWITCH__
    addSectionTitle("手柄与触控", 10.0f);
#else
    addSectionTitle("手柄", 10.0f);
#endif

    auto* rumbleCell = new AppleToggleRow(
#ifdef __SWITCH__
        "HD 手柄震动",
#else
        "手柄震动",
#endif
        m_cfg.rumbleEnabled,
        pal,
        [this](bool on) {
            m_cfg.rumbleEnabled = on;
            m_store.saveConfig(m_cfg);
            levelup::feedback::applyConfig(
                m_cfg.uiSoundEnabled, m_cfg.uiHapticEnabled, m_cfg.rumbleEnabled, m_cfg.rumbleStrength);
        });
    list->addView(rumbleCell);

    auto* rumbleStrCell = new AppleSliderRow(
#ifdef __SWITCH__
        "HD 震动强度",
#else
        "震动强度",
#endif
        0,
        100,
        5,
        std::clamp(m_cfg.rumbleStrength, 0, 100),
        "%",
        pal,
        [this](int val) {
            m_cfg.rumbleStrength = std::clamp(val, 0, 100);
            m_store.saveConfig(m_cfg);
            levelup::feedback::applyConfig(
                m_cfg.uiSoundEnabled, m_cfg.uiHapticEnabled, m_cfg.rumbleEnabled, m_cfg.rumbleStrength);
        });
    list->addView(rumbleStrCell);

    auto* uiHapticCell = new AppleToggleRow(
#ifdef __SWITCH__
        "界面微震动反馈",
#else
        "界面震动反馈",
#endif
        m_cfg.uiHapticEnabled,
        pal,
        [this](bool on) {
            m_cfg.uiHapticEnabled = on;
            m_store.saveConfig(m_cfg);
            levelup::feedback::applyConfig(
                m_cfg.uiSoundEnabled, m_cfg.uiHapticEnabled, m_cfg.rumbleEnabled, m_cfg.rumbleStrength);
        });
    list->addView(uiHapticCell);

#ifndef __SWITCH__
    auto* swapAbxyCell = new AppleToggleRow(
        "按键翻转 (A-B / X-Y 互换)",
        m_cfg.abxyLayoutMode == AppConfig::kAbxyBothXbox,
        pal,
        [this](bool on) {
            m_cfg.abxyLayoutMode =
                on ? AppConfig::kAbxyBothXbox : AppConfig::kAbxySwitch;
            m_store.saveConfig(m_cfg);
            // 必须延迟到确认键松开后再切换映射，否则同一颗按键会在下一帧被当成
            // 「返回」把设置面板当场关掉（见 input_swap_defer.hpp 的说明）。
            requestSwapInputKeysDeferred(on);
        });
    list->addView(swapAbxyCell);
#endif

#ifdef __SWITCH__
    auto* invertYCell = new AppleToggleRow(
        "反转摇杆 Y 轴",
        m_cfg.invertStickY,
        pal,
        [this](bool on) {
            m_cfg.invertStickY = on;
            m_store.saveConfig(m_cfg);
        });
    list->addView(invertYCell);

    auto* abxyCell = new AppleSelectorRow(
        "按键布局 (A-B, X-Y)",
        {"NS 布局（游戏/软件均原生）", "游戏 Xbox / 软件 NS", "游戏与软件均 Xbox"},
        normalizeAbxyLayoutMode(m_cfg.abxyLayoutMode),
        pal,
        [this](int idx) {
            m_cfg.abxyLayoutMode = normalizeAbxyLayoutMode(idx);
            m_store.saveConfig(m_cfg);
            const bool swapUi = isUiXboxAbxy(m_cfg.abxyLayoutMode);
            // 同「按键翻转」：等动作键松开再切映射，避免确认键被当成返回。
            requestSwapInputKeysDeferred(swapUi);
        });
    list->addView(abxyCell);

    auto* mouseModeCell = new AppleSelectorRow(
        "触屏鼠标模式",
        {"点击模式（触屏直点）", "触控板模式（滑动/轻点）", "鼠标锁定（仅响应悬浮按钮）"},
        normalizeTouchMouseMode(m_cfg.touchMouseMode),
        pal,
        [this](int idx) {
            m_cfg.touchMouseMode = normalizeTouchMouseMode(idx);
            m_store.saveConfig(m_cfg);
        });
    list->addView(mouseModeCell);

    addSectionTitle("陀螺仪辅助瞄准", 10.0f);

    auto* gyroModeCell = new AppleSelectorRow(
        "陀螺仪辅助瞄准",
        {"关闭", "仅按住 ZL 开启", "常开"},
        normalizeGyroMode(m_cfg.gyroMode),
        pal,
        [this](int idx) {
            m_cfg.gyroMode = normalizeGyroMode(idx);
            m_store.saveConfig(m_cfg);
        });
    list->addView(gyroModeCell);

    auto* gyroTargetCell = new AppleSelectorRow(
        "陀螺仪输出模式",
        {"右摇杆（通用兼容）", "相对鼠标（FPS 精准）"},
        normalizeGyroTarget(m_cfg.gyroTarget),
        pal,
        [this](int idx) {
            m_cfg.gyroTarget = normalizeGyroTarget(idx);
            m_store.saveConfig(m_cfg);
        });
    list->addView(gyroTargetCell);

    auto* gyroSensCell = new AppleSliderRow(
        "陀螺仪灵敏度",
        50,
        300,
        10,
        normalizeGyroSensitivity(m_cfg.gyroSensitivity),
        "%",
        pal,
        [this](int val) {
            m_cfg.gyroSensitivity = std::clamp(val, 50, 300);
            m_store.saveConfig(m_cfg);
        });
    list->addView(gyroSensCell);

    auto* gyroInvertCell = new AppleToggleRow(
        "陀螺仪反转 Y 轴",
        m_cfg.gyroInvertY,
        pal,
        [this](bool on) {
            m_cfg.gyroInvertY = on;
            m_store.saveConfig(m_cfg);
        });
    list->addView(gyroInvertCell);
#endif
#if defined(PLATFORM_ANDROID)
    auto* androidSurfaceCell = new AppleToggleRow(
        "MediaCodec 零拷贝渲染 (Surface)",
        Settings::instance().use_android_surface(),
        pal,
        [](bool on) {
            Settings::instance().set_use_android_surface(on);
            Settings::instance().save();
        });
    list->addView(androidSurfaceCell);
#endif

    scroll->setContentView(list);
    panel->addView(scroll);

    auto* doneBtn = new ApplePillButton("完成", AppleButtonTone::Primary, pal, 46.0f, 13.0f);
    doneBtn->setMarginTop(10.0f);
    doneBtn->registerClickAction([closeModal](brls::View*) {
        closeModal();
        return true;
    });
    panel->addView(doneBtn);
    backdrop->addView(panel);

    backdrop->registerAction(
        "返回",
        brls::BUTTON_B,
        [closeModal](brls::View*) {
            closeModal();
            return true;
        },
        false,
        false,
        brls::SOUND_BACK);

    brls::Application::pushActivity(new TranslucentModalActivity(backdrop),
                                    brls::TransitionAnimation::NONE);
    if (initialFocus) {
        brls::Application::giveFocus(initialFocus);
    }
}

void LevelUpLobbyActivity::refreshUserInfoAsync() {
    if (m_cfg.cred.sessionKey.empty()) {
        return;
    }
    if (!isNetworkReady()) {
        m_nextUserInfoRefreshAllowed =
            std::chrono::steady_clock::now() + std::chrono::seconds(5);
        return;
    }
    if (m_userInfoBusy.exchange(true)) {
        return;
    }
    if (m_userInfoThread.joinable()) {
        m_userInfoThread.join();
    }

    const std::string deviceId = m_cfg.deviceId;
    const api::Credentials cred = m_cfg.cred;
    const bool needPowerProducts = !m_hasPowerProducts;
    const std::string avatarUrlLoaded = m_avatarUrlLoaded;
    std::shared_ptr<std::atomic<bool>> alive = m_alive;

    m_userInfoThread = std::thread([this, alive, deviceId, cred, needPowerProducts, avatarUrlLoaded]() {
        api::Client client(deviceId, cred);
        api::UserInfo info;
        std::string userErr;
        const bool gotUser = client.getUserInfo(info, &userErr, &m_lobbyCancel, 10L);

        api::PowerProductsInfo powerProd;
        bool gotPowerProd = false;
        if (needPowerProducts && !m_lobbyCancel.load()) {
            std::string ppErr;
            gotPowerProd = client.getPowerProducts(powerProd, &ppErr, &m_lobbyCancel, 8L);
        }

        // 头像只在 URL 变化时下载：头像很小（约 8 KB），失败下次刷新再试
        std::vector<uint8_t> avatarRgba;
        int avatarW = 0;
        int avatarH = 0;
        bool gotAvatar = false;
        if (gotUser && info.userId > 0 && !info.headImg.empty() &&
            info.headImg != avatarUrlLoaded && !m_lobbyCancel.load()) {
            gotAvatar = fetchAvatarRgba(info.headImg, &m_lobbyCancel, avatarRgba, avatarW, avatarH);
        }

        brls::sync([this,
                    alive,
                    gotUser,
                    info,
                    gotPowerProd,
                    powerProd,
                    gotAvatar,
                    avatarRgba = std::move(avatarRgba),
                    avatarW,
                    avatarH]() {
            m_userInfoBusy.store(false);
            if (!alive->load()) {
                return;
            }
            if (gotPowerProd) {
                m_powerProducts = powerProd;
                m_hasPowerProducts = true;
            }
            const auto doneNow = std::chrono::steady_clock::now();
            if (!gotUser || info.userId <= 0) {
                m_nextUserInfoRefreshAllowed = doneNow + std::chrono::seconds(15);
                return;
            }
            m_lastUserInfoRefresh = doneNow;
            m_nextUserInfoRefreshAllowed = doneNow + std::chrono::seconds(60);
            const bool uidChanged = (m_cfg.cred.userId != info.userId);
            m_userInfo = info;
            m_hasUserInfo = true;
            m_cfg.cred.userId = info.userId;
            if (!info.nickName.empty()) {
                m_cfg.cred.nickName = info.nickName;
            }
            if (!info.mobile.empty()) {
                m_cfg.cred.mobile = info.mobile;
            }
            m_store.saveConfig(m_cfg);
            if (uidChanged) {
                m_detailCache.clear();
                m_recent = m_store.loadRecent(m_cfg.cred.userId);
                m_favorites = m_store.loadFavorites(m_cfg.cred.userId);
                // 换号后旧头像不能再留在界面上
                if (info.headImg != m_avatarUrlLoaded) {
                    resetAvatarState();
                }
            }
            applyAvatarResult(
                gotAvatar, info.headImg, std::move(avatarRgba), avatarW, avatarH);
            updateHeaderUi();
        });
    });
}

void LevelUpLobbyActivity::applyAvatarResult(bool gotAvatar,
                                             const std::string& headImgUrl,
                                             std::vector<uint8_t> rgba,
                                             int w,
                                             int h) {
    if (headImgUrl.empty()) {
        // 账号没有头像地址：清掉旧头像，界面退回小人图标
        resetAvatarState();
        return;
    }
    if (!gotAvatar || rgba.empty() || w <= 0 || h <= 0) {
        return;
    }
    if (headImgUrl == m_avatarUrlLoaded && m_avatarReady) {
        return;
    }
    m_avatarRgba = std::move(rgba);
    m_avatarTexW = w;
    m_avatarTexH = h;
    m_avatarUrlLoaded = headImgUrl;
    m_avatarReady = true;
    if (m_accountAvatar) {
        applyRgbaTexture(m_accountAvatar, m_avatarRgba, m_avatarTexW, m_avatarTexH);
    }
    logInfo("[Lobby] account avatar ready " + std::to_string(w) + "x" + std::to_string(h));
}

void LevelUpLobbyActivity::resetAvatarState() {
    m_avatarReady = false;
    m_avatarUrlLoaded.clear();
    m_avatarRgba.clear();
    m_avatarTexW = 0;
    m_avatarTexH = 0;
    if (m_accountAvatar) {
        m_accountAvatar->clear();
    }
}

void LevelUpLobbyActivity::refreshOnlineDataAsync(bool notifyResult) {
    if (!isNetworkReady()) {
        if (notifyResult) {
            brls::Application::notify("网络未连接，请等待 Wi-Fi 重连");
        }
        return;
    }
    if (m_netBusy.exchange(true)) {
        if (notifyResult) {
            brls::Application::notify("正在刷新，请稍候...");
        }
        return;
    }
    if (m_netThread.joinable()) {
        m_netThread.join();
    }

    const std::string deviceId = m_cfg.deviceId;
    const api::Credentials cred = m_cfg.cred;
    const GamesLibrary baseLib = m_library;
    const std::string avatarUrlLoaded = m_avatarUrlLoaded;
    std::shared_ptr<std::atomic<bool>> alive = m_alive;

    m_netThread = std::thread([this, alive, deviceId, cred, baseLib, notifyResult, avatarUrlLoaded]() {
        api::Client client(deviceId, cred);

        api::UserInfo info;
        bool gotUser = false;
        std::string userErr;
        api::PowerProductsInfo powerProd;
        bool gotPowerProd = false;
        std::vector<RecentEntry> remoteRecent;
        bool gotRecent = false;
        std::vector<std::string> remoteFavorites;
        bool gotFavorites = false;

        if (!cred.sessionKey.empty() && !m_lobbyCancel.load()) {
            gotUser = client.getUserInfo(info, &userErr, &m_lobbyCancel, 10L);
            if (!m_lobbyCancel.load()) {
                std::string ppErr;
                gotPowerProd = client.getPowerProducts(powerProd, &ppErr, &m_lobbyCancel, 8L);
            }
            if (!m_lobbyCancel.load()) {
                api::ListGamesResult recentRes;
                std::string recentErr;
                if (client.listGames(1, 100, recentRes, &recentErr, &m_lobbyCancel, "recent")) {
                    gotRecent = true;
                    const int64_t nowSec = static_cast<int64_t>(std::time(nullptr));
                    remoteRecent.reserve(recentRes.list.size());
                    for (size_t idx = 0; idx < recentRes.list.size(); ++idx) {
                        if (!recentRes.list[idx].gameId.empty()) {
                            remoteRecent.push_back(
                                {recentRes.list[idx].gameId, nowSec - static_cast<int64_t>(idx)});
                        }
                    }
                }
            }
            if (!m_lobbyCancel.load()) {
                api::ListGamesResult favRes;
                std::string favErr;
                if (client.listGames(1, 100, favRes, &favErr, &m_lobbyCancel, "collected")) {
                    gotFavorites = true;
                    remoteFavorites.reserve(favRes.list.size());
                    for (const auto& item : favRes.list) {
                        if (!item.gameId.empty()) {
                            remoteFavorites.push_back(item.gameId);
                        }
                    }
                }
            }
        }

        std::vector<api::GameListItem> allOnline;
        bool gotGames = false;
        std::string listErr;
        for (int page = 1; page <= 5; ++page) {
            if (m_lobbyCancel.load()) {
                break;
            }
            api::ListGamesResult pageRes;
            if (!client.listGames(page, 100, pageRes, &listErr, &m_lobbyCancel)) {
                break;
            }
            gotGames = true;
            if (pageRes.list.empty()) {
                break;
            }
            allOnline.insert(allOnline.end(), pageRes.list.begin(), pageRes.list.end());
            if (static_cast<int>(pageRes.list.size()) < 100) {
                break;
            }
        }

        GamesLibrary merged;
        if (gotGames && !allOnline.empty()) {
            merged = Store::mergeOnlineGames(baseLib, allOnline);
        }

        // 头像：只在 URL 变化时下载；网络失败保留旧头像，下次刷新自动重试
        std::vector<uint8_t> avatarRgba;
        int avatarW = 0;
        int avatarH = 0;
        bool gotAvatar = false;
        if (gotUser && info.userId > 0 && !info.headImg.empty() &&
            info.headImg != avatarUrlLoaded && !m_lobbyCancel.load()) {
            gotAvatar = fetchAvatarRgba(info.headImg, &m_lobbyCancel, avatarRgba, avatarW, avatarH);
        }

        brls::sync([this,
                    alive,
                    gotUser,
                    info,
                    userErr,
                    gotPowerProd,
                    powerProd,
                    gotRecent,
                    remoteRecent = std::move(remoteRecent),
                    gotFavorites,
                    remoteFavorites = std::move(remoteFavorites),
                    gotGames,
                    onlineCount = allOnline.size(),
                    merged = std::move(merged),
                    notifyResult,
                    gotAvatar,
                    avatarRgba = std::move(avatarRgba),
                    avatarW,
                    avatarH]() {
            m_netBusy.store(false);
            if (!alive->load()) {
                return;
            }

            if (gotPowerProd) {
                m_powerProducts = powerProd;
                m_hasPowerProducts = true;
            }

            if (gotUser && info.userId > 0) {
                const auto doneNow = std::chrono::steady_clock::now();
                m_lastUserInfoRefresh = doneNow;
                m_nextUserInfoRefreshAllowed = doneNow + std::chrono::seconds(60);
                const bool uidChanged = (m_cfg.cred.userId != info.userId);
                m_userInfo = info;
                m_hasUserInfo = true;
                m_cfg.cred.userId = info.userId;
                if (!info.nickName.empty()) {
                    m_cfg.cred.nickName = info.nickName;
                }
                if (!info.mobile.empty()) {
                    m_cfg.cred.mobile = info.mobile;
                }
                m_store.saveConfig(m_cfg);
                if (uidChanged) {
                    m_detailCache.clear();
                    m_recent = m_store.loadRecent(m_cfg.cred.userId);
                    m_favorites = m_store.loadFavorites(m_cfg.cred.userId);
                    if (info.headImg != m_avatarUrlLoaded) {
                        resetAvatarState();
                    }
                }
                applyAvatarResult(
                    gotAvatar, info.headImg, std::move(avatarRgba), avatarW, avatarH);
            }

            bool listChanged = false;
            if (gotRecent) {
                m_recent = std::move(remoteRecent);
                m_store.saveRecent(m_cfg.cred.userId, m_recent);
                listChanged = true;
            }
            if (gotFavorites) {
                m_favorites = std::move(remoteFavorites);
                m_store.saveFavorites(m_cfg.cred.userId, m_favorites);
                listChanged = true;
            }

            if (gotGames && !merged.games.empty()) {
                m_library = std::move(merged);
                m_store.saveLibrary(m_library);
                listChanged = true;
            }

            if (listChanged) {
                const auto& stack = brls::Application::getActivitiesStack();
                if (!stack.empty() && stack.back() == this) {
                    rebuildCategoryStrip();
                    rebuildGameGrid();
                } else {
                    m_needsGridRebuild = true;
                }
            }

            updateHeaderUi();
            if (notifyResult) {
                if (gotGames) {
                    brls::Application::notify("已更新在线目录（" + std::to_string(onlineCount) + " 款）");
                } else if (gotUser) {
                    brls::Application::notify("已刷新账号信息");
                } else {
                    brls::Application::notify("刷新失败，请检查网络连接");
                }
            }
        });
    });
}

void LevelUpLobbyActivity::checkForUpdatesAsync(bool userInitiated) {
#ifndef __SWITCH__
    {
    if (!updater::isGizletRuntime()) {
        if (userInitiated) {
            brls::Application::notify("当前平台请通过 GitHub Release 更新；R36S / Gizlet 版本支持应用内在线更新");
        }
        return;
    }
    if (m_updateCheckBusy.exchange(true)) {
        if (userInitiated) {
            brls::Application::notify("正在检查更新，请稍候...");
        }
        return;
    }
    if (m_updateCheckThread.joinable()) {
        m_updateCheckThread.join();
    }
    if (userInitiated) {
        brls::Application::notify("正在通过 GitHub 国内镜像检查 R36S 更新...");
    }
    std::shared_ptr<std::atomic<bool>> alive = m_alive;
    const std::string dataDir = m_store.rootDir();
    m_updateCheckThread = std::thread([this, alive, dataDir, userInitiated]() {
        updater::UpdateManifest manifest;
        bool hasUpdate = false;
        std::string err;
        const bool ok =
            updater::checkGizletUpdate(APP_VERSION, manifest, hasUpdate, &err, dataDir, &m_updateCancel);
        brls::sync([this, alive, ok, hasUpdate, manifest = std::move(manifest), err, userInitiated]() {
            m_updateCheckBusy.store(false);
            if (!alive->load()) {
                return;
            }
            if (!ok) {
                if (userInitiated) {
                    brls::Application::notify("检查 R36S 更新失败：" + err);
                }
                return;
            }
            if (!hasUpdate) {
                m_gizletAvailableUpdate.reset();
                updateHeaderUi();
                if (userInitiated) {
                    brls::Application::notify(std::string("当前已是最新版本 (v") + APP_VERSION + ")");
                }
                return;
            }
            m_gizletAvailableUpdate = manifest;
            updateHeaderUi();
            if (userInitiated) {
                openGizletUpdateModal(*m_gizletAvailableUpdate);
                return;
            }
            if (manifest.version != m_cfg.ignoredUpdateVersion && !m_updatePromptShown) {
                m_updatePromptShown = true;
                if (isForegroundActivity()) {
                    openGizletUpdateModal(*m_gizletAvailableUpdate);
                } else {
                    brls::Application::notify("发现新版本 v" + manifest.version + "，可点击顶栏角标更新");
                }
            }
        });
    });
    return;
    }
#endif
    if (m_updateCheckBusy.exchange(true)) {
        if (userInitiated) {
            brls::Application::notify("正在检查更新，请稍候...");
        }
        return;
    }
    if (m_updateCheckThread.joinable()) {
        m_updateCheckThread.join();
    }
    if (userInitiated) {
        brls::Application::notify("正在检查新版本...");
    }

    std::shared_ptr<std::atomic<bool>> alive = m_alive;
    const std::string dataDir = m_store.rootDir();

    m_updateCheckThread = std::thread([this, alive, dataDir, userInitiated]() {
        updater::UpdateManifest manifest;
        bool hasUpdate = false;
        std::string err;
        const bool ok =
            updater::checkForUpdate(APP_VERSION, manifest, hasUpdate, &err, dataDir, &m_updateCancel);

        brls::sync([this, alive, ok, hasUpdate, manifest = std::move(manifest), err, userInitiated]() {
            m_updateCheckBusy.store(false);
            if (!alive->load()) {
                return;
            }
            if (!ok) {
                if (userInitiated) {
                    brls::Application::notify("检查更新失败：" + err);
                }
                return;
            }
            if (!hasUpdate) {
                m_availableUpdate.reset();
                updateHeaderUi();
                if (userInitiated) {
                    brls::Application::notify(std::string("当前已是最新版本 (v") + APP_VERSION + ")");
                }
                return;
            }

            m_availableUpdate = manifest;
            updateHeaderUi();

            if (userInitiated) {
                openUpdateModal(*m_availableUpdate);
                return;
            }

            if (manifest.version != m_cfg.ignoredUpdateVersion && !m_updatePromptShown) {
                m_updatePromptShown = true;
                if (isForegroundActivity()) {
                    openUpdateModal(*m_availableUpdate);
                } else {
                    brls::Application::notify("发现新版本 v" + manifest.version + "，可点击顶栏角标更新");
                }
            }
        });
    });
}

void LevelUpLobbyActivity::openUpdateModal(const updater::UpdateManifest& manifest) {
    const bool isDarkSnapshot = m_isDarkTheme;
    const LobbyPalette& pal = currentLobbyPalette(isDarkSnapshot);

    auto formatMiB = [](uint64_t bytes) -> std::string {
        char buf[32];
        const double mib = static_cast<double>(bytes) / (1024.0 * 1024.0);
        std::snprintf(buf, sizeof(buf), "%.1f MB", mib);
        return std::string(buf);
    };

    auto formatSpeed = [](double bps) -> std::string {
        char buf[32];
        if (bps >= 1024.0 * 1024.0) {
            std::snprintf(buf, sizeof(buf), "%.1f MB/s", bps / (1024.0 * 1024.0));
        } else if (bps >= 1024.0) {
            std::snprintf(buf, sizeof(buf), "%.0f KB/s", bps / 1024.0);
        } else {
            std::snprintf(buf, sizeof(buf), "%.0f B/s", bps);
        }
        return std::string(buf);
    };

    auto* backdrop = new brls::Box(brls::Axis::COLUMN);
    backdrop->setJustifyContent(brls::JustifyContent::CENTER);
    backdrop->setAlignItems(brls::AlignItems::CENTER);
    backdrop->setBackgroundColor(pal.modalBackdrop);

    const float cw =
        brls::Application::contentWidth > 0.0f ? brls::Application::contentWidth : 1280.0f;
    const float ch =
        brls::Application::contentHeight > 0.0f ? brls::Application::contentHeight : 720.0f;
    auto* panel = new StyledSurfaceBox(brls::Axis::COLUMN);
    panel->setWidth(std::min(640.0f, cw * 0.94f));
    panel->setHeight(std::min(600.0f, ch * 0.92f));
    panel->setPadding(24.0f);
    panel->setSurfaceRadius(20.0f);
    panel->setSurfaceColors(pal.modalBg, pal.modalBorder);
    panel->setSurfaceBorderWidth(1.0f);
    panel->setSurfaceShadow(
        true, pal.modalShadowInner, nvgRGBA(0, 0, 0, 0), 12.0f, 30.0f, 2.0f);
    panel->setAlignItems(brls::AlignItems::STRETCH);

    auto* headerRow = new brls::Box(brls::Axis::ROW);
    headerRow->setJustifyContent(brls::JustifyContent::SPACE_BETWEEN);
    headerRow->setAlignItems(brls::AlignItems::CENTER);
    headerRow->setMarginBottom(12.0f);

    auto* titleLeft = new brls::Box(brls::Axis::ROW);
    titleLeft->setAlignItems(brls::AlignItems::CENTER);
    auto* dlIcon = new VectorIconView(VectorIconKind::Download, 22.0f, pal.accent);
    dlIcon->setMarginRight(10.0f);
    titleLeft->addView(dlIcon);

    auto* titleLbl = new brls::Label();
    titleLbl->setText("发现新版本 v" + manifest.version);
    titleLbl->setFontSize(22.0f);
    titleLbl->setTextColor(pal.inkPrimary);
    titleLeft->addView(titleLbl);
    headerRow->addView(titleLeft);

    auto* verPill = new StyledSurfaceBox(brls::Axis::ROW);
    verPill->setPadding(4.0f, 10.0f, 4.0f, 10.0f);
    verPill->setSurfaceRadius(10.0f);
    verPill->setSurfaceColors(pal.accentSoftBg, nvgRGBA(0, 0, 0, 0));
    verPill->setSurfaceBorderWidth(0.0f);
    auto* verPillLbl = new brls::Label();
    verPillLbl->setText(std::string("v") + APP_VERSION + " -> v" + manifest.version);
    verPillLbl->setFontSize(12.5f);
    verPillLbl->setTextColor(pal.accentText);
    verPill->addView(verPillLbl);
    headerRow->addView(verPill);
    panel->addView(headerRow);

    auto* infoCard = new StyledSurfaceBox(brls::Axis::COLUMN);
    infoCard->setGrow(1.0f);
    infoCard->setPadding(14.0f, 16.0f, 14.0f, 16.0f);
    infoCard->setMarginBottom(14.0f);
    infoCard->setSurfaceRadius(14.0f);
    infoCard->setSurfaceColors(pal.modalSurface, pal.hairline);
    infoCard->setSurfaceBorderWidth(1.0f);

    const auto& primaryMirror = manifest.mirrors.front();
    std::string metaText;
    if (primaryMirror.encoding != "raw" && primaryMirror.downloadSize > 0 && manifest.size > 0) {
        metaText = "下载包: " + formatMiB(primaryMirror.downloadSize) + " (" +
                   primaryMirror.encoding + " 压缩，解压后 " + formatMiB(manifest.size) + ")";
    } else if (manifest.size > 0) {
        metaText = "文件大小: " + formatMiB(manifest.size);
    } else {
        metaText = "目标文件: " + manifest.filename;
    }
    metaText += "  ·  主节点: " + primaryMirror.name + " (共 " +
                std::to_string(manifest.mirrors.size()) + " 个节点)";

    auto* metaLbl = new brls::Label();
    metaLbl->setText(metaText);
    metaLbl->setFontSize(13.5f);
    metaLbl->setSingleLine(false);
    metaLbl->setTextColor(pal.accentText);
    metaLbl->setMarginBottom(8.0f);
    infoCard->addView(metaLbl);

    auto* notesScroll = new AppleScrollingFrame(m_isDarkTheme);
    notesScroll->setGrow(1.0f);
    notesScroll->setMinHeight(140.0f);
    notesScroll->setMarginBottom(8.0f);
    notesScroll->setScrollingBehavior(brls::ScrollingBehavior::CENTERED);
    notesScroll->setEdgeFade(true, pal.modalBg);

    auto* notesBox = new StyledSurfaceBox(brls::Axis::COLUMN);
    notesBox->setHeight(brls::View::AUTO);
    notesBox->setPadding(6.0f, 12.0f, 6.0f, 8.0f);
    notesBox->setSurfaceRadius(8.0f);
    notesBox->setSurfaceColors(nvgRGBA(0, 0, 0, 0), nvgRGBA(0, 0, 0, 0), pal.cardBorderFocused);
    notesBox->setSurfaceBorderWidth(1.0f);
    notesBox->setFocusable(true);
    notesBox->setHideHighlight(true);
    notesBox->setFocusElevation(true, 0.0f, 1.0f, 1.35f, nvgRGBA(0, 0, 0, 0));
    notesBox->setAlignItems(brls::AlignItems::STRETCH);

    auto* notesLbl = new brls::Label();
    notesLbl->setText(manifest.changelog.empty() ? std::string("包含稳定性优化与功能更新。")
                                                 : manifest.changelog);
    notesLbl->setFontSize(14.5f);
    notesLbl->setSingleLine(false);
    notesLbl->setTextColor(pal.inkPrimary);
    notesBox->addView(notesLbl);

    notesScroll->setContentView(notesBox);
    infoCard->addView(notesScroll);

    auto* safetyLbl = new brls::Label();
    safetyLbl->setText("安全更新：先下载到隐藏临时文件并校验 SHA-256，不覆盖运行中的程序；重启进入新版后自动清理旧版。");
    safetyLbl->setFontSize(12.0f);
    safetyLbl->setSingleLine(false);
    safetyLbl->setTextColor(pal.inkTertiary);
    infoCard->addView(safetyLbl);
    panel->addView(infoCard);

    auto* progressBox = new StyledSurfaceBox(brls::Axis::COLUMN);
    progressBox->setPadding(12.0f, 16.0f, 12.0f, 16.0f);
    progressBox->setMarginBottom(14.0f);
    progressBox->setSurfaceRadius(12.0f);
    progressBox->setSurfaceColors(pal.modalSurface, pal.hairline);
    progressBox->setSurfaceBorderWidth(1.0f);
    progressBox->setVisibility(brls::Visibility::GONE);

    auto* stageLbl = new brls::Label();
    stageLbl->setText("准备连接更新节点...");
    stageLbl->setFontSize(13.5f);
    stageLbl->setSingleLine(true);
    stageLbl->setTextColor(pal.inkPrimary);
    stageLbl->setMarginBottom(8.0f);
    progressBox->addView(stageLbl);

    auto* progressBar = new UpdateProgressBar();
    progressBar->setColors(pal.hairline, pal.accent);
    progressBar->setMarginBottom(8.0f);
    progressBox->addView(progressBar);

    auto* statsLbl = new brls::Label();
    statsLbl->setText("0.0 MB / 0.0 MB (0%)");
    statsLbl->setFontSize(12.5f);
    statsLbl->setSingleLine(true);
    statsLbl->setTextColor(pal.inkSecondary);
    progressBox->addView(statsLbl);
    panel->addView(progressBox);

    auto* statusLbl = new brls::Label();
    statusLbl->setFontSize(14.0f);
    statusLbl->setSingleLine(false);
    statusLbl->setMarginBottom(12.0f);
    statusLbl->setVisibility(brls::Visibility::GONE);
    panel->addView(statusLbl);

    std::shared_ptr<std::atomic<bool>> alive = m_alive;
    auto modalOpen = std::make_shared<std::atomic<bool>>(true);
    auto completedPath = std::make_shared<std::string>();
    auto installLocked = std::make_shared<std::atomic<bool>>(false);
    auto updateComplete = std::make_shared<std::atomic<bool>>(false);

    auto closeModal = [this, modalOpen, installLocked](std::function<void()> afterClose = nullptr) {
        if (installLocked->load()) {
            return;
        }
        m_updateCancel.store(true);
        if (modalOpen->exchange(false)) {
            brls::sync([after = std::move(afterClose)]() {
                brls::Application::popActivity(brls::TransitionAnimation::NONE);
                if (after) {
                    after();
                }
            });
        }
    };

    auto* btnRow = new brls::Box(brls::Axis::ROW);
    btnRow->setJustifyContent(brls::JustifyContent::FLEX_END);

    auto* ignoreBtn = new ApplePillButton("忽略此版", AppleButtonTone::Secondary, pal, 44.0f, 12.0f);
    ignoreBtn->setMinWidth(120.0f);
    ignoreBtn->setMarginRight(10.0f);

    auto* laterBtn = new ApplePillButton("暂不更新", AppleButtonTone::Secondary, pal, 44.0f, 12.0f);
    laterBtn->setMinWidth(124.0f);
    laterBtn->setMarginRight(10.0f);

    auto* primaryBtn = new ApplePillButton("立即更新", AppleButtonTone::Primary, pal, 44.0f, 12.0f);
    primaryBtn->setMinWidth(176.0f);

    btnRow->addView(ignoreBtn);
    btnRow->addView(laterBtn);
    btnRow->addView(primaryBtn);
    panel->addView(btnRow);

    auto startDownload = [this,
                          alive,
                          modalOpen,
                          manifest,
                          isDarkSnapshot,
                          formatMiB,
                          formatSpeed,
                          progressBox,
                          stageLbl,
                          progressBar,
                          statsLbl,
                          statusLbl,
                          ignoreBtn,
                          laterBtn,
                          primaryBtn,
                          completedPath,
                          installLocked,
                          updateComplete]() {
        if (updateComplete->load()) {
#ifdef __SWITCH__
            if (updater::canHotRestartToNewNro()) {
                std::string err;
                if (updater::scheduleHotRestart(*completedPath, &err)) {
                    modalOpen->store(false);
                    brls::Application::popActivity(brls::TransitionAnimation::NONE);
                    brls::Application::quit();
                } else {
                    brls::Application::notify("重启切换失败：" + err);
                }
            } else {
                modalOpen->store(false);
                brls::Application::popActivity(brls::TransitionAnimation::NONE);
                brls::Application::quit();
            }
#endif
            return;
        }
        if (m_updateDownloadBusy.load()) {
            return;
        }

        m_updateCancel.store(true);
        if (m_updateDownloadThread.joinable()) {
            m_updateDownloadThread.join();
        }
        m_updateCancel.store(false);
        m_updateDownloadBusy.store(true);

        const LobbyPalette& p = currentLobbyPalette(isDarkSnapshot);
        statusLbl->setVisibility(brls::Visibility::GONE);
        progressBox->setVisibility(brls::Visibility::VISIBLE);
        progressBar->setProgress(0.0f);
        stageLbl->setText("正在连接主节点...");
        stageLbl->setTextColor(p.inkPrimary);
        statsLbl->setText("准备下载 " + manifest.filename);
        ignoreBtn->setVisibility(brls::Visibility::GONE);
        primaryBtn->setVisibility(brls::Visibility::GONE);
        laterBtn->setText("取消下载");
        laterBtn->setEnabled(true);
        brls::Application::giveFocus(laterBtn);

        const std::string launchPath = Settings::instance().launch_path();
        const std::string dataDir = m_store.rootDir();

        m_updateDownloadThread = std::thread([this,
                                              alive,
                                              modalOpen,
                                              manifest,
                                              launchPath,
                                              dataDir,
                                              isDarkSnapshot,
                                              formatMiB,
                                              formatSpeed,
                                              stageLbl,
                                              progressBar,
                                              statsLbl,
                                              statusLbl,
                                              laterBtn,
                                              primaryBtn,
                                              completedPath,
                                              installLocked,
                                              updateComplete]() {
            auto onProgress = [alive,
                               modalOpen,
                               formatMiB,
                               formatSpeed,
                               stageLbl,
                               progressBar,
                               statsLbl,
                               laterBtn,
                               installLocked](const updater::DownloadProgress& prog) {
                if (prog.stage == "installing") {
                    installLocked->store(true);
                }
                brls::sync([alive,
                            modalOpen,
                            prog,
                            formatMiB,
                            formatSpeed,
                            stageLbl,
                            progressBar,
                            statsLbl,
                            laterBtn]() {
                    if (!alive->load() || !modalOpen->load()) {
                        return;
                    }
                    const std::string prefix = "节点 " + std::to_string(prog.mirrorIndex + 1) + "/" +
                                               std::to_string(std::max<size_t>(1, prog.mirrorCount)) +
                                               "：" + prog.mirrorName;
                    if (prog.stage == "connecting") {
                        stageLbl->setText(prefix + "（连接中）");
                        progressBar->setProgress(0.0f);
                        statsLbl->setText("正在请求更新文件...");
                    } else if (prog.stage == "failover") {
                        stageLbl->setText("当前节点不可用，自动切换至 " + prefix);
                        progressBar->setProgress(0.0f);
                        statsLbl->setText("等待备用节点响应...");
                    } else if (prog.stage == "verifying") {
                        stageLbl->setText("下载完成，正在校验 SHA-256 与 NRO 结构...");
                        progressBar->setProgress(1.0f);
                        statsLbl->setText("请勿退出程序");
                    } else if (prog.stage == "installing") {
                        stageLbl->setText("校验通过，正在写入新版本...");
                        progressBar->setProgress(1.0f);
                        laterBtn->setEnabled(false);
                    } else {
                        stageLbl->setText(prefix);
                        if (prog.totalBytes > 0) {
                            const float ratio = static_cast<float>(prog.downloadedBytes) /
                                                static_cast<float>(prog.totalBytes);
                            progressBar->setProgress(ratio);
                            const int pct = static_cast<int>(std::lround(std::clamp(ratio, 0.0f, 1.0f) * 100.0f));
                            statsLbl->setText(formatMiB(prog.downloadedBytes) + " / " +
                                              formatMiB(prog.totalBytes) + " (" + std::to_string(pct) +
                                              "%)  ·  " + formatSpeed(prog.speedBytesPerSec));
                        } else {
                            statsLbl->setText(formatMiB(prog.downloadedBytes) + "  ·  " +
                                              formatSpeed(prog.speedBytesPerSec));
                        }
                    }
                });
            };

            std::string installedPath;
            std::string err;
            const bool ok = updater::downloadAndInstallUpdate(manifest,
                                                              launchPath,
                                                              APP_VERSION,
                                                              onProgress,
                                                              &m_updateCancel,
                                                              installedPath,
                                                              &err,
                                                              dataDir);
            installLocked->store(false);

            brls::sync([this,
                        alive,
                        modalOpen,
                        ok,
                        installedPath,
                        err,
                        manifest,
                        isDarkSnapshot,
                        stageLbl,
                        progressBar,
                        statsLbl,
                        statusLbl,
                        laterBtn,
                        primaryBtn,
                        completedPath,
                        updateComplete]() {
                m_updateDownloadBusy.store(false);
                if (!alive->load() || !modalOpen->load()) {
                    return;
                }
                const LobbyPalette& p = currentLobbyPalette(isDarkSnapshot);
                laterBtn->setEnabled(true);

                if (!ok) {
                    stageLbl->setText("更新失败");
                    stageLbl->setTextColor(p.dangerText);
                    statsLbl->setText("原运行版本未受影响");
                    statusLbl->setText("错误：" + err);
                    statusLbl->setTextColor(p.dangerText);
                    statusLbl->setVisibility(brls::Visibility::VISIBLE);
                    primaryBtn->setText("重试");
                    primaryBtn->setVisibility(brls::Visibility::VISIBLE);
                    laterBtn->setText("关闭");
                    brls::Application::giveFocus(primaryBtn);
                    return;
                }

                *completedPath = installedPath;
                updateComplete->store(true);
                m_availableUpdate.reset();
                updateHeaderUi();

                stageLbl->setText("新版本 v" + manifest.version + " 已就绪！");
                stageLbl->setTextColor(p.successText);
                progressBar->setProgress(1.0f);
                statsLbl->setText("已保存至：" + installedPath);

                if (updater::canHotRestartToNewNro()) {
                    statusLbl->setText("点击「立即重启进入新版」即可直接加载新版本；旧版将在进入新版后自动清理。");
                    statusLbl->setTextColor(p.successText);
                    statusLbl->setVisibility(brls::Visibility::VISIBLE);
                    primaryBtn->setText("立即重启进入新版");
                    primaryBtn->setVisibility(brls::Visibility::VISIBLE);
                    laterBtn->setText("稍后重启");
                    brls::Application::giveFocus(primaryBtn);
                } else {
                    statusLbl->setText(
                        "已安全安装新版文件。点击「立即退出重启」关闭本软件后从桌面重新打开，"
                        "引导器会自动拉起新版并清理旧文件。");
                    statusLbl->setTextColor(p.successText);
                    statusLbl->setVisibility(brls::Visibility::VISIBLE);
                    primaryBtn->setText("立即退出重启");
                    primaryBtn->setVisibility(brls::Visibility::VISIBLE);
                    laterBtn->setText("稍后退出");
                    brls::Application::giveFocus(primaryBtn);
                }
            });
        });
    };

    ignoreBtn->registerClickAction([this, manifest, closeModal](brls::View*) {
        m_cfg.ignoredUpdateVersion = manifest.version;
        m_store.saveConfig(m_cfg);
        brls::Application::notify("已忽略 v" + manifest.version + " 自动弹窗，仍可在设置中更新");
        closeModal();
        return true;
    });
    laterBtn->registerClickAction([closeModal](brls::View*) {
        closeModal();
        return true;
    });
    primaryBtn->registerClickAction([startDownload](brls::View*) {
        startDownload();
        return true;
    });

    backdrop->addView(panel);
    backdrop->registerAction(
        "返回",
        brls::BUTTON_B,
        [closeModal](brls::View*) {
            closeModal();
            return true;
        },
        false,
        false,
        brls::SOUND_BACK);

    brls::Application::pushActivity(new TranslucentModalActivity(backdrop),
                                    brls::TransitionAnimation::NONE);
    brls::Application::giveFocus(primaryBtn);
}

void LevelUpLobbyActivity::openGizletUpdateModal(const updater::UpdateManifest& manifest) {
    const bool isDarkSnapshot = m_isDarkTheme;
    const LobbyPalette& pal = currentLobbyPalette(isDarkSnapshot);

    auto formatMiB = [](uint64_t bytes) -> std::string {
        char buf[32];
        const double mib = static_cast<double>(bytes) / (1024.0 * 1024.0);
        std::snprintf(buf, sizeof(buf), "%.1f MB", mib);
        return std::string(buf);
    };

    auto* backdrop = new brls::Box(brls::Axis::COLUMN);
    backdrop->setJustifyContent(brls::JustifyContent::CENTER);
    backdrop->setAlignItems(brls::AlignItems::CENTER);
    backdrop->setBackgroundColor(pal.modalBackdrop);

    const float cw =
        brls::Application::contentWidth > 0.0f ? brls::Application::contentWidth : 1280.0f;
    const float ch =
        brls::Application::contentHeight > 0.0f ? brls::Application::contentHeight : 720.0f;
    auto* panel = new StyledSurfaceBox(brls::Axis::COLUMN);
    panel->setWidth(std::min(600.0f, cw * 0.94f));
    panel->setHeight(std::min(560.0f, ch * 0.92f));
    panel->setPadding(24.0f);
    panel->setSurfaceRadius(20.0f);
    panel->setSurfaceColors(pal.modalBg, pal.modalBorder);
    panel->setSurfaceBorderWidth(1.0f);
    panel->setSurfaceShadow(
        true, pal.modalShadowInner, nvgRGBA(0, 0, 0, 0), 12.0f, 30.0f, 2.0f);
    panel->setAlignItems(brls::AlignItems::STRETCH);

    auto* titleLbl = new brls::Label();
    titleLbl->setText("发现 R36S 新版本 v" + manifest.version);
    titleLbl->setFontSize(22.0f);
    titleLbl->setTextColor(pal.inkPrimary);
    titleLbl->setMarginBottom(8.0f);
    panel->addView(titleLbl);

    auto* metaLbl = new brls::Label();
    metaLbl->setText("v" + std::string(APP_VERSION) + " -> v" + manifest.version +
                     " · 更新包 " + formatMiB(manifest.size) + " · GitHub 镜像 " +
                     std::to_string(manifest.mirrors.size()) + " 个");
    metaLbl->setFontSize(13.5f);
    metaLbl->setTextColor(pal.accentText);
    metaLbl->setSingleLine(false);
    metaLbl->setMarginBottom(10.0f);
    panel->addView(metaLbl);

    auto* infoCard = new StyledSurfaceBox(brls::Axis::COLUMN);
    infoCard->setGrow(1.0f);
    infoCard->setPadding(14.0f, 16.0f, 14.0f, 16.0f);
    infoCard->setMarginBottom(12.0f);
    infoCard->setSurfaceRadius(14.0f);
    infoCard->setSurfaceColors(pal.modalSurface, pal.hairline);
    infoCard->setSurfaceBorderWidth(1.0f);

    auto* notesScroll = new AppleScrollingFrame(isDarkSnapshot);
    notesScroll->setGrow(1.0f);
    notesScroll->setScrollingBehavior(brls::ScrollingBehavior::CENTERED);
    notesScroll->setEdgeFade(true, pal.modalSurface);
    auto* notesLbl = new brls::Label();
    notesLbl->setText(manifest.changelog.empty() ? std::string("稳定性改进与 R36S 专项优化。")
                                                 : manifest.changelog);
    notesLbl->setFontSize(14.5f);
    notesLbl->setSingleLine(false);
    notesLbl->setTextColor(pal.inkPrimary);
    notesScroll->setContentView(notesLbl);
    infoCard->addView(notesScroll);

    auto* noteLbl = new brls::Label();
    noteLbl->setText("下载走 GitHub 国内代理镜像并校验 SHA-256；校验通过后交给 Gizlet 商店更新（屏幕会要求确认）。");
    noteLbl->setFontSize(12.0f);
    noteLbl->setSingleLine(false);
    noteLbl->setTextColor(pal.inkTertiary);
    noteLbl->setMarginTop(8.0f);
    infoCard->addView(noteLbl);
    panel->addView(infoCard);

    auto* progressBox = new StyledSurfaceBox(brls::Axis::COLUMN);
    progressBox->setPadding(12.0f, 16.0f, 12.0f, 16.0f);
    progressBox->setMarginBottom(12.0f);
    progressBox->setSurfaceRadius(12.0f);
    progressBox->setSurfaceColors(pal.modalSurface, pal.hairline);
    progressBox->setSurfaceBorderWidth(1.0f);
    progressBox->setVisibility(brls::Visibility::GONE);

    auto* stageLbl = new brls::Label();
    stageLbl->setText("准备下载更新包...");
    stageLbl->setFontSize(13.5f);
    stageLbl->setSingleLine(true);
    stageLbl->setTextColor(pal.inkPrimary);
    stageLbl->setMarginBottom(8.0f);
    progressBox->addView(stageLbl);

    auto* progressBar = new UpdateProgressBar();
    progressBar->setColors(pal.hairline, pal.accent);
    progressBar->setMarginBottom(8.0f);
    progressBox->addView(progressBar);

    auto* statsLbl = new brls::Label();
    statsLbl->setText("0.0 MB / 0.0 MB");
    statsLbl->setFontSize(12.5f);
    statsLbl->setSingleLine(true);
    statsLbl->setTextColor(pal.inkSecondary);
    progressBox->addView(statsLbl);
    panel->addView(progressBox);

    auto* statusLbl = new brls::Label();
    statusLbl->setFontSize(13.5f);
    statusLbl->setSingleLine(false);
    statusLbl->setMarginBottom(10.0f);
    statusLbl->setVisibility(brls::Visibility::GONE);
    panel->addView(statusLbl);

    auto* btnRow = new brls::Box(brls::Axis::ROW);
    btnRow->setJustifyContent(brls::JustifyContent::FLEX_END);
    auto* laterBtn = new ApplePillButton("暂不更新", AppleButtonTone::Secondary, pal, 44.0f, 12.0f);
    laterBtn->setMinWidth(124.0f);
    laterBtn->setMarginRight(10.0f);
    auto* primaryBtn = new ApplePillButton("立即更新", AppleButtonTone::Primary, pal, 44.0f, 12.0f);
    primaryBtn->setMinWidth(170.0f);
    btnRow->addView(laterBtn);
    btnRow->addView(primaryBtn);
    panel->addView(btnRow);

    std::shared_ptr<std::atomic<bool>> alive = m_alive;
    auto modalOpen = std::make_shared<std::atomic<bool>>(true);

    auto closeModal = [this, modalOpen]() {
        m_updateCancel.store(true);
        if (modalOpen->exchange(false)) {
            brls::sync([]() {
                brls::Application::popActivity(brls::TransitionAnimation::NONE);
            });
        }
    };

    auto startUpdate = [this,
                        alive,
                        modalOpen,
                        manifest,
                        isDarkSnapshot,
                        pal,
                        formatMiB,
                        progressBox,
                        stageLbl,
                        progressBar,
                        statsLbl,
                        statusLbl,
                        laterBtn,
                        primaryBtn]() {
        if (m_updateDownloadBusy.load()) {
            return;
        }
        m_updateCancel.store(true);
        if (m_updateDownloadThread.joinable()) {
            m_updateDownloadThread.join();
        }
        m_updateCancel.store(false);
        m_updateDownloadBusy.store(true);

        progressBox->setVisibility(brls::Visibility::VISIBLE);
        progressBar->setProgress(0.0f);
        statusLbl->setVisibility(brls::Visibility::GONE);
        stageLbl->setText("正在连接 GitHub 国内镜像...");
        stageLbl->setTextColor(pal.inkPrimary);
        statsLbl->setText("准备下载 " + manifest.filename);
        primaryBtn->setVisibility(brls::Visibility::GONE);
        laterBtn->setText("取消下载");
        laterBtn->setEnabled(true);
        brls::Application::giveFocus(laterBtn);

        const std::string dataDir = m_store.rootDir();
        m_updateDownloadThread = std::thread([this,
                                              alive,
                                              modalOpen,
                                              manifest,
                                              dataDir,
                                              isDarkSnapshot,
                                              formatMiB,
                                              stageLbl,
                                              progressBar,
                                              statsLbl,
                                              statusLbl,
                                              laterBtn,
                                              primaryBtn]() {
            auto onProgress = [alive,
                               modalOpen,
                               formatMiB,
                               stageLbl,
                               progressBar,
                               statsLbl](const updater::DownloadProgress& prog) {
                brls::sync([alive, modalOpen, prog, formatMiB, stageLbl, progressBar, statsLbl]() {
                    if (!alive->load() || !modalOpen->load()) {
                        return;
                    }
                    const std::string prefix = "节点 " + std::to_string(prog.mirrorIndex + 1) + "/" +
                                               std::to_string(std::max<size_t>(1, prog.mirrorCount)) +
                                               "：" + prog.mirrorName;
                    if (prog.stage == "connecting") {
                        stageLbl->setText(prefix + "（连接中）");
                        progressBar->setProgress(0.0f);
                        statsLbl->setText("正在请求更新包...");
                    } else if (prog.stage == "failover") {
                        stageLbl->setText("当前节点不可用，切换至 " + prefix);
                        progressBar->setProgress(0.0f);
                        statsLbl->setText("等待备用节点响应...");
                    } else if (prog.stage == "verifying") {
                        stageLbl->setText("下载完成，正在校验 SHA-256 与 .gzl 结构...");
                        progressBar->setProgress(1.0f);
                        statsLbl->setText("请勿退出程序");
                    } else {
                        stageLbl->setText(prefix);
                        if (prog.totalBytes > 0) {
                            const float ratio = static_cast<float>(prog.downloadedBytes) /
                                                static_cast<float>(prog.totalBytes);
                            progressBar->setProgress(ratio);
                            const int pct = static_cast<int>(std::lround(std::clamp(ratio, 0.0f, 1.0f) * 100.0f));
                            statsLbl->setText(formatMiB(prog.downloadedBytes) + " / " +
                                              formatMiB(prog.totalBytes) + " (" + std::to_string(pct) + "%)");
                        } else {
                            statsLbl->setText(formatMiB(prog.downloadedBytes));
                        }
                    }
                });
            };

            std::string packagePath;
            std::string err;
            const bool ok = updater::downloadGizletUpdate(
                manifest, onProgress, &m_updateCancel, packagePath, &err, dataDir);
            if (!ok) {
                brls::sync([this, alive, modalOpen, isDarkSnapshot, err, stageLbl, statsLbl, statusLbl, laterBtn, primaryBtn]() {
                    m_updateDownloadBusy.store(false);
                    if (!alive->load() || !modalOpen->load()) {
                        return;
                    }
                    const LobbyPalette& p = currentLobbyPalette(isDarkSnapshot);
                    stageLbl->setText("下载或校验失败");
                    stageLbl->setTextColor(p.dangerText);
                    statsLbl->setText("原有版本不受影响");
                    statusLbl->setText("错误：" + err);
                    statusLbl->setTextColor(p.dangerText);
                    statusLbl->setVisibility(brls::Visibility::VISIBLE);
                    primaryBtn->setText("重试");
                    primaryBtn->setVisibility(brls::Visibility::VISIBLE);
                    laterBtn->setText("关闭");
                    brls::Application::giveFocus(primaryBtn);
                });
                return;
            }

            brls::sync([alive, modalOpen, stageLbl, statsLbl]() {
                if (!alive->load() || !modalOpen->load()) {
                    return;
                }
                stageLbl->setText("校验通过，等待 Gizlet 商店确认安装...");
                statsLbl->setText("请在屏幕提示中按方向键与 A 确认；B 可取消");
            });

            std::string cliOut;
            const int rc = updater::requestGizletStoreUpgrade(&cliOut);

            brls::sync([this,
                        alive,
                        modalOpen,
                        packagePath,
                        cliOut,
                        rc,
                        isDarkSnapshot,
                        stageLbl,
                        progressBar,
                        statsLbl,
                        statusLbl,
                        laterBtn,
                        primaryBtn]() {
                m_updateDownloadBusy.store(false);
                if (!alive->load() || !modalOpen->load()) {
                    return;
                }
                const LobbyPalette& p = currentLobbyPalette(isDarkSnapshot);
                progressBar->setProgress(1.0f);
                stageLbl->setText("更新包已下载并通过 SHA-256 校验");
                stageLbl->setTextColor(p.successText);
                statsLbl->setText("已保存至：" + packagePath);
                if (rc == 0) {
                    statusLbl->setText("已提交到 Gizlet 商店更新队列，请按屏幕提示确认安装；"
                                       "安装完成后请从启动器重新打开 LevelUP。");
                    statusLbl->setTextColor(p.successText);
                } else if (rc == 75) {
                    statusLbl->setText("更新请求已提交。返回启动器后会弹出确认框，确认后完成安装；"
                                       "已校验的更新包也保留在上述路径。");
                    statusLbl->setTextColor(p.successText);
                } else {
                    std::string hint = "当前未能自动交给 Gizlet 商店安装（" +
                                       (cliOut.empty() ? std::string("gizlet 不可用") : cliOut) + "）。";
                    hint += "请通过 Gizlet 远程连接（Settings → Remote Connection）上传更新包，"
                            "或在 SSH 中执行：gizlet install " + packagePath;
                    statusLbl->setText(hint);
                    statusLbl->setTextColor(p.accentText);
                }
                statusLbl->setVisibility(brls::Visibility::VISIBLE);
                primaryBtn->setVisibility(brls::Visibility::GONE);
                laterBtn->setText("关闭");
                laterBtn->setEnabled(true);
                brls::Application::giveFocus(laterBtn);
            });
        });
    };

    laterBtn->registerClickAction([closeModal, startUpdate](brls::View*) {
        closeModal();
        return true;
    });
    primaryBtn->registerClickAction([startUpdate](brls::View*) {
        startUpdate();
        return true;
    });

    backdrop->addView(panel);
    backdrop->registerAction(
        "返回",
        brls::BUTTON_B,
        [closeModal](brls::View*) {
            closeModal();
            return true;
        },
        false,
        false,
        brls::SOUND_BACK);

    brls::Application::pushActivity(new TranslucentModalActivity(backdrop),
                                    brls::TransitionAnimation::NONE);
    brls::Application::giveFocus(primaryBtn);
}

} // namespace levelup::ui
