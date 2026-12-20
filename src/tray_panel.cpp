#include "tray_panel.hpp"

#include <windowsx.h>
#include <objidl.h>
#include <shellscalingapi.h>
#include <algorithm>
#include <array>
#include <cmath>
#include <cstdint>
#include <cstdio>
#include <deque>
#include <string_view>

namespace Gdiplus { using std::min; using std::max; }
#include <gdiplus.h>

#pragma comment(lib, "gdiplus.lib")
#pragma comment(lib, "shcore.lib")
#pragma comment(lib, "user32.lib")
#pragma comment(lib, "gdi32.lib")

namespace music {
namespace {
using namespace Gdiplus;

constexpr wchar_t kClassName[] = L"NeteaseMusic.TrayPanel.1";
constexpr DWORD kExStyle = WS_EX_LAYERED | WS_EX_TOOLWINDOW | WS_EX_TOPMOST;
constexpr float kCardW = 228.f;
constexpr float kCardHCompact = 187.f;
constexpr float kCardHWithRestore = 221.f;
constexpr float kShadowPad = 12.f;
constexpr float kRadius = 16.f;
inline float cardHeightFor(bool showRestore) { return showRestore ? kCardHWithRestore : kCardHCompact; }

enum class HitId {
    None,
    Header,
    Mode,
    Prev,
    Play,
    Next,
    DesktopLyrics,
    Mute,
    VolumeTrack,
    ToggleWindow,
    Exit
};

struct Box {
    float x = 0, y = 0, w = 0, h = 0;
    float end() const { return x + w; }
    float bottom() const { return y + h; }
    float midX() const { return x + w * .5f; }
    float midY() const { return y + h * .5f; }
    bool contains(float px, float py) const {
        return px >= x && px <= x + w && py >= y && py <= y + h;
    }
};

std::wstring wide(std::string_view text) {
    if (text.empty()) return {};
    int n = MultiByteToWideChar(CP_UTF8, 0, text.data(), int(text.size()), nullptr, 0);
    if (n <= 0) return {};
    std::wstring out(size_t(n), L'\0');
    MultiByteToWideChar(CP_UTF8, 0, text.data(), int(text.size()), out.data(), n);
    return out;
}

Color rgbColor(unsigned hex, BYTE a = 255) {
    return Color(a, BYTE((hex >> 16) & 255u), BYTE((hex >> 8) & 255u), BYTE(hex & 255u));
}

Color mixColor(Color a, Color b, float t, BYTE alphaOverride = 255) {
    t = std::clamp(t, 0.f, 1.f);
    auto lerpByte = [&](BYTE u, BYTE v) -> BYTE {
        return BYTE(std::clamp(std::lround(u + (v - u) * t), 0L, 255L));
    };
    return Color(alphaOverride, lerpByte(a.GetR(), b.GetR()), lerpByte(a.GetG(), b.GetG()), lerpByte(a.GetB(), b.GetB()));
}

float relativeLuminance(unsigned hex) {
    auto ch = [](unsigned v) {
        float c = float(v & 255u) / 255.f;
        return c <= 0.03928f ? c / 12.92f : std::pow((c + 0.055f) / 1.055f, 2.4f);
    };
    return 0.2126f * ch(hex >> 16) + 0.7152f * ch(hex >> 8) + 0.0722f * ch(hex);
}

void addRoundRect(GraphicsPath& path, const RectF& r, float radius) {
    const float d = std::min({radius * 2.f, r.Width, r.Height});
    if (d <= 0.1f) {
        path.AddRectangle(r);
        return;
    }
    path.AddArc(r.X, r.Y, d, d, 180.f, 90.f);
    path.AddArc(r.GetRight() - d, r.Y, d, d, 270.f, 90.f);
    path.AddArc(r.GetRight() - d, r.GetBottom() - d, d, d, 0.f, 90.f);
    path.AddArc(r.X, r.GetBottom() - d, d, d, 90.f, 90.f);
    path.CloseFigure();
}

void fillRoundRect(Graphics& g, const RectF& r, float radius, Color fill) {
    GraphicsPath path;
    addRoundRect(path, r, radius);
    SolidBrush brush(fill);
    g.FillPath(&brush, &path);
}

void strokeRoundRect(Graphics& g, const RectF& r, float radius, Color col, float width) {
    GraphicsPath path;
    addRoundRect(path, r, radius);
    Pen pen(col, width);
    g.DrawPath(&pen, &path);
}

struct Surface {
    HDC dc{};
    HBITMAP bitmap{};
    HGDIOBJ old{};
    BYTE* pixels{};
    int w{}, h{};
    Surface(int width, int height) : w(width), h(height) {
        BITMAPINFO bi{};
        auto& b = bi.bmiHeader;
        b.biSize = sizeof(b);
        b.biWidth = w;
        b.biHeight = -h;
        b.biPlanes = 1;
        b.biBitCount = 32;
        b.biCompression = BI_RGB;
        dc = CreateCompatibleDC(nullptr);
        if (!dc) return;
        void* data{};
        bitmap = CreateDIBSection(dc, &bi, DIB_RGB_COLORS, &data, nullptr, 0);
        if (!bitmap) return;
        old = SelectObject(dc, bitmap);
        if (old && old != HGDI_ERROR) pixels = static_cast<BYTE*>(data);
    }
    Surface(const Surface&) = delete;
    Surface& operator=(const Surface&) = delete;
    ~Surface() {
        if (old && old != HGDI_ERROR) SelectObject(dc, old);
        if (bitmap) DeleteObject(bitmap);
        if (dc) DeleteDC(dc);
    }
};

struct Layout {
    Box card{};
    Box header, cover;
    Box modeBtn, prevBtn, playBtn, nextBtn, lyricsBtn;
    Box muteBtn, volTrack, volHit;
    Box restoreRow, exitRow;
    float dividerY = 0;

    explicit Layout(bool showRestore) {
        card = {kShadowPad, kShadowPad, kCardW, cardHeightFor(showRestore)};
        const float x = card.x + 12.f;
        const float innerW = card.w - 24.f;
        header = {card.x + 8.f, card.y + 8.f, card.w - 16.f, 48.f};
        cover = {header.x + 6.f, header.y + 6.f, 36.f, 36.f};

        const float transportY = card.y + 62.f;
        const float cx = card.midX();
        playBtn = {cx - 18.f, transportY, 36.f, 36.f};
        prevBtn = {cx - 60.f, transportY + 4.f, 28.f, 28.f};
        nextBtn = {cx + 32.f, transportY + 4.f, 28.f, 28.f};
        modeBtn = {x, transportY + 4.f, 28.f, 28.f};
        lyricsBtn = {card.end() - 12.f - 28.f, transportY + 4.f, 28.f, 28.f};

        const float volY = card.y + 106.f;
        muteBtn = {x, volY + 1.f, 24.f, 24.f};
        volTrack = {muteBtn.end() + 6.f, volY + 10.5f, innerW - 24.f - 6.f - 32.f, 4.5f};
        volHit = {volTrack.x - 4.f, volY, volTrack.w + 8.f, 26.f};

        dividerY = card.y + 141.f;
        if (showRestore) {
            restoreRow = {card.x + 8.f, card.y + 147.f, card.w - 16.f, 32.f};
            exitRow = {card.x + 8.f, card.y + 181.f, card.w - 16.f, 32.f};
        } else {
            restoreRow = {};
            exitRow = {card.x + 8.f, card.y + 147.f, card.w - 16.f, 32.f};
        }
    }

    HitId hitTest(float lx, float ly, bool showRestore) const {
        if (header.contains(lx, ly)) return HitId::Header;
        if (playBtn.contains(lx, ly)) return HitId::Play;
        if (prevBtn.contains(lx, ly)) return HitId::Prev;
        if (nextBtn.contains(lx, ly)) return HitId::Next;
        if (modeBtn.contains(lx, ly)) return HitId::Mode;
        if (lyricsBtn.contains(lx, ly)) return HitId::DesktopLyrics;
        if (muteBtn.contains(lx, ly)) return HitId::Mute;
        if (volHit.contains(lx, ly)) return HitId::VolumeTrack;
        if (showRestore && restoreRow.contains(lx, ly)) return HitId::ToggleWindow;
        if (exitRow.contains(lx, ly)) return HitId::Exit;
        return HitId::None;
    }
};

void drawText(Graphics& g, const Font& font, const std::wstring& text, const RectF& rect, Color color,
              StringAlignment align = StringAlignmentNear) {
    if (text.empty()) return;
    StringFormat fmt;
    fmt.SetAlignment(align);
    fmt.SetLineAlignment(StringAlignmentCenter);
    fmt.SetFormatFlags(StringFormatFlagsNoWrap);
    fmt.SetTrimming(StringTrimmingEllipsisCharacter);
    SolidBrush brush(color);
    g.DrawString(text.c_str(), int(text.size()), &font, rect, &fmt, &brush);
}

void drawMusicBars(Graphics& g, float cx, float cy, float size, float z, Color color) {
    const float bars[] = {0.36f, 0.72f, 0.96f, 0.56f, 0.80f};
    const float barW = size * 0.12f * z;
    const float gap = size * 0.18f * z;
    const float startX = cx - 2.f * gap;
    for (int i = 0; i < 5; ++i) {
        const float bh = bars[i] * size * z;
        fillRoundRect(g, RectF(startX + i * gap - barW * .5f, cy - bh * .5f, barW, bh), barW * .5f, color);
    }
}

void drawTransportIcon(Graphics& g, HitId which, float cx, float cy, float z, Color color,
                       bool playing, bool shuffle, int repeat) {
    Pen pen(color, 1.75f * z);
    pen.SetStartCap(LineCapRound);
    pen.SetEndCap(LineCapRound);
    pen.SetLineJoin(LineJoinRound);
    SolidBrush brush(color);

    if (which == HitId::Play) {
        if (playing) {
            fillRoundRect(g, RectF(cx - 5.2f * z, cy - 6.8f * z, 3.6f * z, 13.6f * z), 1.4f * z, color);
            fillRoundRect(g, RectF(cx + 1.6f * z, cy - 6.8f * z, 3.6f * z, 13.6f * z), 1.4f * z, color);
        } else {
            PointF tri[3] = {
                {cx - 4.4f * z, cy - 6.8f * z},
                {cx + 6.8f * z, cy},
                {cx - 4.4f * z, cy + 6.8f * z}
            };
            g.FillPolygon(&brush, tri, 3);
        }
        return;
    }
    if (which == HitId::Prev || which == HitId::Next) {
        const float dir = which == HitId::Next ? 1.f : -1.f;
        PointF tri[3] = {
            {cx - dir * 5.0f * z, cy - 5.2f * z},
            {cx + dir * 2.6f * z, cy},
            {cx - dir * 5.0f * z, cy + 5.2f * z}
        };
        g.FillPolygon(&brush, tri, 3);
        fillRoundRect(g, RectF(cx + (dir > 0 ? 3.5f : -5.8f) * z, cy - 5.2f * z, 2.2f * z, 10.4f * z), 1.1f * z, color);
        return;
    }
    if (which == HitId::Mode) {
        if (shuffle) {
            g.DrawLine(&pen, cx - 6.5f * z, cy - 4.2f * z, cx + 6.f * z, cy + 4.2f * z);
            g.DrawLine(&pen, cx - 6.5f * z, cy + 4.2f * z, cx + 6.f * z, cy - 4.2f * z);
            g.DrawLine(&pen, cx + 2.8f * z, cy - 4.4f * z, cx + 6.2f * z, cy - 4.2f * z);
            g.DrawLine(&pen, cx + 6.2f * z, cy - 4.2f * z, cx + 5.6f * z, cy - 1.0f * z);
            g.DrawLine(&pen, cx + 2.8f * z, cy + 4.4f * z, cx + 6.2f * z, cy + 4.2f * z);
            g.DrawLine(&pen, cx + 6.2f * z, cy + 4.2f * z, cx + 5.6f * z, cy + 1.0f * z);
        } else {
            GraphicsPath top, bot;
            top.AddLine(cx - 6.f * z, cy + 1.f * z, cx - 6.f * z, cy - 3.5f * z);
            top.AddLine(cx - 6.f * z, cy - 3.5f * z, cx + 6.f * z, cy - 3.5f * z);
            g.DrawPath(&pen, &top);
            g.DrawLine(&pen, cx + 3.4f * z, cy - 6.f * z, cx + 6.2f * z, cy - 3.5f * z);
            g.DrawLine(&pen, cx + 3.4f * z, cy - 1.f * z, cx + 6.2f * z, cy - 3.5f * z);
            bot.AddLine(cx + 6.f * z, cy - 1.f * z, cx + 6.f * z, cy + 3.5f * z);
            bot.AddLine(cx + 6.f * z, cy + 3.5f * z, cx - 6.f * z, cy + 3.5f * z);
            g.DrawPath(&pen, &bot);
            g.DrawLine(&pen, cx - 3.4f * z, cy + 1.f * z, cx - 6.2f * z, cy + 3.5f * z);
            g.DrawLine(&pen, cx - 3.4f * z, cy + 6.f * z, cx - 6.2f * z, cy + 3.5f * z);
            if (repeat == 2) {
                g.FillEllipse(&brush, cx - 2.f * z, cy - 2.f * z, 4.f * z, 4.f * z);
            }
        }
    }
}

void drawSpeakerIcon(Graphics& g, float cx, float cy, float z, double vol, Color color) {
    Pen pen(color, 1.65f * z);
    pen.SetStartCap(LineCapRound);
    pen.SetEndCap(LineCapRound);
    pen.SetLineJoin(LineJoinRound);
    PointF body[6] = {
        {cx - 6.5f * z, cy - 2.6f * z},
        {cx - 3.2f * z, cy - 2.6f * z},
        {cx + 0.6f * z, cy - 5.8f * z},
        {cx + 0.6f * z, cy + 5.8f * z},
        {cx - 3.2f * z, cy + 2.6f * z},
        {cx - 6.5f * z, cy + 2.6f * z}
    };
    g.DrawPolygon(&pen, body, 6);
    if (vol <= 0.001) {
        g.DrawLine(&pen, cx + 3.2f * z, cy - 2.6f * z, cx + 7.2f * z, cy + 2.6f * z);
        g.DrawLine(&pen, cx + 7.2f * z, cy - 2.6f * z, cx + 3.2f * z, cy + 2.6f * z);
    } else {
        g.DrawArc(&pen, RectF(cx - 0.8f * z, cy - 3.4f * z, 5.2f * z, 6.8f * z), -48.f, 96.f);
        if (vol > 0.45) {
            g.DrawArc(&pen, RectF(cx - 1.2f * z, cy - 5.6f * z, 8.6f * z, 11.2f * z), -50.f, 100.f);
        }
    }
}

void drawLyricsIcon(Graphics& g, const Font& font, float cx, float cy, float z,
                    bool active, bool locked, Color accent, Color normal) {
    const RectF box(cx - 9.5f * z, cy - 8.5f * z, 19.f * z, 17.f * z);
    if (active) {
        fillRoundRect(g, box, 4.5f * z, Color(42, accent.GetR(), accent.GetG(), accent.GetB()));
    }
    strokeRoundRect(g, box, 4.5f * z, active ? accent : normal, 1.35f * z);
    drawText(g, font, L"词", RectF(box.X, box.Y - 0.5f * z, box.Width, box.Height),
             active ? accent : normal, StringAlignmentCenter);
    if (active && !locked) {
        SolidBrush dot(accent);
        g.FillEllipse(&dot, box.GetRight() - 2.6f * z, box.Y - 1.4f * z, 4.2f * z, 4.2f * z);
    }
}

void drawWindowIcon(Graphics& g, float cx, float cy, float z, bool restore, Color color) {
    Pen pen(color, 1.6f * z);
    pen.SetStartCap(LineCapRound);
    pen.SetEndCap(LineCapRound);
    strokeRoundRect(g, RectF(cx - 6.5f * z, cy - 5.5f * z, 13.f * z, 11.f * z), 2.2f * z, color, 1.55f * z);
    g.DrawLine(&pen, cx - 6.f * z, cy - 2.2f * z, cx + 6.f * z, cy - 2.2f * z);
    if (!restore) {
        g.DrawLine(&pen, cx - 2.5f * z, cy + 2.f * z, cx + 2.5f * z, cy + 2.f * z);
    }
}

void drawExitIcon(Graphics& g, float cx, float cy, float z, Color color) {
    Pen pen(color, 1.65f * z);
    pen.SetStartCap(LineCapRound);
    pen.SetEndCap(LineCapRound);
    pen.SetLineJoin(LineJoinRound);
    g.DrawArc(&pen, RectF(cx - 5.6f * z, cy - 5.4f * z, 11.2f * z, 11.2f * z), -45.f, 270.f);
    g.DrawLine(&pen, cx, cy - 6.8f * z, cx, cy - 0.8f * z);
}

void drawCoverArt(Graphics& g, const RectF& box, float radius, const TrayPanelState& s, float z, Color accent) {
    GraphicsPath clip;
    addRoundRect(clip, box, radius);
    GraphicsState saved = g.Save();
    g.SetClip(&clip);
    if (s.coverW > 0 && s.coverH > 0 && s.coverRgba.size() >= size_t(s.coverW) * s.coverH * 4) {
        std::vector<BYTE> bgra(size_t(s.coverW) * s.coverH * 4);
        for (size_t i = 0; i < bgra.size(); i += 4) {
            bgra[i + 0] = s.coverRgba[i + 2];
            bgra[i + 1] = s.coverRgba[i + 1];
            bgra[i + 2] = s.coverRgba[i + 0];
            bgra[i + 3] = s.coverRgba[i + 3];
        }
        Bitmap bmp(int(s.coverW), int(s.coverH), int(s.coverW * 4), PixelFormat32bppARGB, bgra.data());
        g.SetInterpolationMode(InterpolationModeHighQualityBicubic);
        g.DrawImage(&bmp, box);
    } else {
        LinearGradientBrush bg(PointF(box.X, box.Y), PointF(box.GetRight(), box.GetBottom()),
                               mixColor(Color(255, 36, 38, 48), accent, 0.22f, 255),
                               Color(255, 24, 25, 32));
        g.FillRectangle(&bg, box);
        drawMusicBars(g, box.X + box.Width * .5f, box.Y + box.Height * .5f, 18.f, z, accent);
    }
    g.Restore(saved);
    strokeRoundRect(g, box, radius, Color(42, 255, 255, 255), 1.f * z);
}

void renderPanel(Graphics& g, const TrayPanelState& s, float z, HitId hover, HitId pressed, bool draggingVol) {
    g.SetSmoothingMode(SmoothingModeAntiAlias);
    g.SetTextRenderingHint(TextRenderingHintAntiAliasGridFit);
    g.Clear(Color(0, 0, 0, 0));

    const bool showRestore = s.windowHidden;
    const Layout lay(showRestore);
    auto rc = [&](const Box& b) { return RectF(b.x * z, b.y * z, b.w * z, b.h * z); };

    const Color accent = rgbColor(s.accentRgb & 0xffffffu);
    const Color onAccent = relativeLuminance(s.accentRgb & 0xffffffu) > 0.205f
        ? Color(255, 22, 20, 26) : Color(255, 255, 255, 255);
    const Color ink(246, 246, 247, 251);
    const Color muted(214, 190, 199, 213);
    const Color faint(128, 154, 166, 184);

    // Multi-pass outer shadow matching view.cpp's shadow(pane, 20, .20f).
    for (int i = 5; i > 0; --i) {
        const float a = i * 1.85f;
        const BYTE shAlpha = BYTE(std::lround(255.f * 0.20f * float(6 - i) / 15.f));
        fillRoundRect(g, RectF((lay.card.x - a) * z, (lay.card.y + a * 0.34f) * z,
                               (lay.card.w + 2.f * a) * z, (lay.card.h + 1.55f * a) * z),
                      (kRadius + a) * z, Color(shAlpha, 0, 0, 0));
    }

    // Smoked dark glass body matching queueSurface (dark mode frosted/acrylic card).
    const RectF cardR = rc(lay.card);
    GraphicsPath cardPath;
    addRoundRect(cardPath, cardR, kRadius * z);
    {
        LinearGradientBrush base(
            PointF(cardR.X, cardR.Y), PointF(cardR.X, cardR.GetBottom()),
            mixColor(Color(255, 31, 32, 41), accent, 0.06f, 242),
            mixColor(Color(255, 21, 22, 29), accent, 0.03f, 246));
        g.FillPath(&base, &cardPath);
    }

    // Subtle album/accent ambient wash and top specular glass sheen clipped to the card.
    {
        GraphicsState saved = g.Save();
        g.SetClip(&cardPath);
        LinearGradientBrush accentWash(
            PointF(cardR.X, cardR.Y), PointF(cardR.X, cardR.Y + 190.f * z),
            Color(30, accent.GetR(), accent.GetG(), accent.GetB()),
            Color(0, accent.GetR(), accent.GetG(), accent.GetB()));
        accentWash.SetWrapMode(WrapModeTileFlipXY);
        g.FillRectangle(&accentWash, cardR.X, cardR.Y, cardR.Width, 185.f * z);

        LinearGradientBrush gloss(
            PointF(cardR.X, cardR.Y), PointF(cardR.X, cardR.Y + 52.f * z),
            Color(20, 255, 255, 255), Color(0, 255, 255, 255));
        gloss.SetWrapMode(WrapModeTileFlipXY);
        g.FillRectangle(&gloss, cardR.X, cardR.Y, cardR.Width, 48.f * z);
        g.Restore(saved);
    }

    // Crisp 1px glass edge highlight matching queueSurface's edge(pane, alpha(ink, .13f)).
    strokeRoundRect(g, RectF(cardR.X + 0.5f * z, cardR.Y + 0.5f * z, cardR.Width - 1.f * z, cardR.Height - 1.f * z),
                    kRadius * z, Color(42, 246, 247, 251), 1.f * z);

    FontFamily uiFamily(L"Microsoft YaHei UI");
    Font titleFont(&uiFamily, 12.6f * z, FontStyleBold, UnitPixel);
    Font bodyFont(&uiFamily, 11.8f * z, FontStyleRegular, UnitPixel);
    Font smallFont(&uiFamily, 10.8f * z, FontStyleRegular, UnitPixel);
    Font lyricBadgeFont(&uiFamily, 10.5f * z, FontStyleBold, UnitPixel);

    // 1. Header / Now Playing card
    if (hover == HitId::Header || pressed == HitId::Header) {
        fillRoundRect(g, rc(lay.header), 10.f * z,
                      Color(pressed == HitId::Header ? 34 : 20, 255, 255, 255));
    }
    drawCoverArt(g, rc(lay.cover), 8.f * z, s, z, accent);
    const float textX = lay.cover.end() + 9.f;
    const float textW = lay.header.end() - textX - 6.f;
    const std::wstring trackTitle = s.hasTrack && !s.title.empty() ? wide(s.title) : L"戏音";
    const std::wstring trackSub = s.hasTrack
        ? (s.artist.empty() ? L"未知歌手" : wide(s.artist))
        : L"暂无正在播放的歌曲";
    drawText(g, titleFont, trackTitle, RectF(textX * z, (lay.header.y + 6.f) * z, textW * z, 18.f * z), ink);
    drawText(g, smallFont, trackSub, RectF(textX * z, (lay.header.y + 25.f) * z, textW * z, 16.f * z), muted);

    // 2. Transport Controls
    auto drawRoundBtn = [&](const Box& b, HitId id, bool enabled, bool activeTone = false) {
        if (enabled && (hover == id || pressed == id)) {
            const BYTE a = pressed == id ? 46 : 26;
            const Color base = activeTone ? accent : Color(255, 255, 255, 255);
            fillRoundRect(g, rc(b), b.h * 0.5f * z, Color(a, base.GetR(), base.GetG(), base.GetB()));
        }
    };

    const bool modeActive = s.shuffle || s.repeat > 0;
    drawRoundBtn(lay.modeBtn, HitId::Mode, true, modeActive);
    drawTransportIcon(g, HitId::Mode, lay.modeBtn.midX() * z, lay.modeBtn.midY() * z, z,
                      modeActive ? accent : (hover == HitId::Mode ? ink : muted), false, s.shuffle, s.repeat);

    drawRoundBtn(lay.prevBtn, HitId::Prev, s.hasTrack);
    drawTransportIcon(g, HitId::Prev, lay.prevBtn.midX() * z, lay.prevBtn.midY() * z, z,
                      !s.hasTrack ? faint : (hover == HitId::Prev ? ink : Color(240, 240, 243, 249)),
                      false, false, 0);

    // Primary accent play/pause disc
    {
        const RectF pb = rc(lay.playBtn);
        Color fill = s.hasTrack ? accent : Color(90, 120, 126, 142);
        if (s.hasTrack && pressed == HitId::Play) fill = mixColor(fill, Color(255, 0, 0, 0), 0.14f, 255);
        else if (s.hasTrack && hover == HitId::Play) fill = mixColor(fill, Color(255, 255, 255, 255), 0.10f, 255);
        SolidBrush discBrush(fill);
        g.FillEllipse(&discBrush, pb);
        drawTransportIcon(g, HitId::Play, lay.playBtn.midX() * z, lay.playBtn.midY() * z, z,
                          s.hasTrack ? onAccent : faint, s.playing, false, 0);
    }

    drawRoundBtn(lay.nextBtn, HitId::Next, s.hasTrack);
    drawTransportIcon(g, HitId::Next, lay.nextBtn.midX() * z, lay.nextBtn.midY() * z, z,
                      !s.hasTrack ? faint : (hover == HitId::Next ? ink : Color(240, 240, 243, 249)),
                      false, false, 0);

    drawRoundBtn(lay.lyricsBtn, HitId::DesktopLyrics, true, s.desktopLyrics);
    drawLyricsIcon(g, lyricBadgeFont, lay.lyricsBtn.midX() * z, lay.lyricsBtn.midY() * z, z,
                   s.desktopLyrics, s.desktopLyricLocked, accent,
                   hover == HitId::DesktopLyrics ? ink : muted);

    // 3. Volume Row (matches view.cpp slider language)
    drawRoundBtn(lay.muteBtn, HitId::Mute, true);
    drawSpeakerIcon(g, lay.muteBtn.midX() * z, lay.muteBtn.midY() * z, z, s.volume,
                    hover == HitId::Mute ? accent : (s.volume <= 0.001 ? faint : muted));
    {
        const float vol = float(std::clamp(s.volume, 0.0, 1.0));
        const RectF trackR = rc(lay.volTrack);
        fillRoundRect(g, trackR, trackR.Height * .5f, Color(34, 246, 247, 251));
        if (vol > 0.002f) {
            fillRoundRect(g, RectF(trackR.X, trackR.Y, std::max(trackR.Height, trackR.Width * vol), trackR.Height),
                          trackR.Height * .5f, accent);
        }
        const float thumbX = trackR.X + trackR.Width * vol;
        const float thumbY = trackR.Y + trackR.Height * .5f;
        const float thumbR = (draggingVol ? 7.2f : (hover == HitId::VolumeTrack ? 6.6f : 5.8f)) * z;
        SolidBrush sh(Color(72, 0, 0, 0));
        g.FillEllipse(&sh, thumbX - thumbR - 0.6f * z, thumbY - thumbR + 0.8f * z, (thumbR + 0.6f * z) * 2.f, (thumbR + 0.6f * z) * 2.f);
        SolidBrush core(Color(255, 36, 38, 46));
        g.FillEllipse(&core, thumbX - thumbR, thumbY - thumbR, thumbR * 2.f, thumbR * 2.f);
        Pen ring(accent, 1.6f * z);
        g.DrawEllipse(&ring, thumbX - thumbR, thumbY - thumbR, thumbR * 2.f, thumbR * 2.f);
        SolidBrush dot(accent);
        g.FillEllipse(&dot, thumbX - thumbR * .44f, thumbY - thumbR * .44f, thumbR * .88f, thumbR * .88f);

        wchar_t pct[16]{};
        std::swprintf(pct, 16, L"%d%%", int(std::lround(vol * 100.0)));
        drawText(g, smallFont, pct,
                 RectF((lay.volTrack.end() + 3.f) * z, (lay.volTrack.midY() - 8.f) * z, 29.f * z, 16.f * z),
                 draggingVol ? accent : muted, StringAlignmentFar);
    }

    // Divider
    {
        Pen sep(Color(24, 246, 247, 251), 1.f * z);
        g.DrawLine(&sep, (lay.card.x + 12.f) * z, lay.dividerY * z, (lay.card.end() - 12.f) * z, lay.dividerY * z);
    }

    // 5. Window Action Rows (matching account flyout & song menu)
    auto drawRow = [&](const Box& b, HitId id, const wchar_t* labelText, bool destructive) {
        const bool isHover = hover == id;
        const bool isDown = pressed == id;
        const Color danger(255, 255, 130, 138);
        const Color fg = destructive && (isHover || isDown) ? danger : ink;
        if (isHover || isDown) {
            const Color tint = destructive ? danger : accent;
            fillRoundRect(g, rc(b), 8.f * z, Color(isDown ? 56 : 36, tint.GetR(), tint.GetG(), tint.GetB()));
        }
        const Color iconCol = destructive ? (isHover ? danger : muted) : (isHover ? accent : muted);
        if (id == HitId::ToggleWindow) {
            drawWindowIcon(g, (b.x + 17.f) * z, b.midY() * z, z, s.windowHidden, iconCol);
        } else {
            drawExitIcon(g, (b.x + 17.f) * z, b.midY() * z, z, iconCol);
        }
        drawText(g, bodyFont, labelText, RectF((b.x + 34.f) * z, b.y * z, (b.w - 40.f) * z, b.h * z), fg);
    };

    if (showRestore) drawRow(lay.restoreRow, HitId::ToggleWindow, L"打开 戏音", false);
    drawRow(lay.exitRow, HitId::Exit, L"退出 戏音", true);
}

int encoderClsid(const wchar_t* mime, CLSID* out) {
    UINT num = 0, size = 0;
    GetImageEncodersSize(&num, &size);
    if (!size) return -1;
    std::vector<BYTE> buf(size);
    auto* info = reinterpret_cast<ImageCodecInfo*>(buf.data());
    if (GetImageEncoders(num, size, info) != Ok) return -1;
    for (UINT i = 0; i < num; ++i) {
        if (wcscmp(info[i].MimeType, mime) == 0) {
            *out = info[i].Clsid;
            return int(i);
        }
    }
    return -1;
}

} // namespace

struct TrayPanel::Impl {
    HWND owner{};
    HWND hwnd{};
    ULONG_PTR gdip{};
    bool initialized = false;
    bool shown = false;
    float scale = 1.f;
    int pxW = 0, pxH = 0;
    POINT pos{};
    TrayPanelState state;
    HitId hover = HitId::None;
    HitId pressed = HitId::None;
    bool draggingVol = false;
    bool trackingLeave = false;
    double beforeMute = 0.7;
    std::deque<TrayPanelAction> actions;

    explicit Impl(HWND ownerHwnd) : owner(ownerHwnd) {}
    ~Impl() {
        if (hwnd) DestroyWindow(hwnd);
        if (gdip) GdiplusShutdown(gdip);
    }

    bool init() {
        if (initialized) return true;
        GdiplusStartupInput in;
        if (GdiplusStartup(&gdip, &in, nullptr) != Ok) return false;
        WNDCLASSEXW wc{};
        wc.cbSize = sizeof(wc);
        wc.hInstance = GetModuleHandleW(nullptr);
        wc.lpfnWndProc = wndProc;
        wc.hCursor = LoadCursorW(nullptr, IDC_ARROW);
        wc.lpszClassName = kClassName;
        if (!RegisterClassExW(&wc) && GetLastError() != ERROR_CLASS_ALREADY_EXISTS) {
            GdiplusShutdown(gdip);
            gdip = 0;
            return false;
        }
        initialized = true;
        return true;
    }

    void push(TrayPanelAction::Kind kind, double value = 0.0) {
        actions.push_back({kind, value});
    }

    void setVolumeFromX(float lx) {
        const Layout lay(state.windowHidden);
        const float ratio = std::clamp((lx - lay.volTrack.x) / std::max(1.f, lay.volTrack.w), 0.f, 1.f);
        const double vol = double(ratio);
        if (vol > 0.01) beforeMute = vol;
        state.volume = vol;
        push(TrayPanelAction::Kind::SetVolume, vol);
        paint();
    }

    void openAt(POINT anchor, const TrayPanelState& next) {
        if (!init()) return;
        state = next;
        if (state.volume > 0.01) beforeMute = state.volume;
        hover = HitId::None;
        pressed = HitId::None;
        draggingVol = false;

        HMONITOR mon = MonitorFromPoint(anchor, MONITOR_DEFAULTTONEAREST);
        UINT dpiX = 96, dpiY = 96;
        if (FAILED(GetDpiForMonitor(mon, MDT_EFFECTIVE_DPI, &dpiX, &dpiY))) dpiX = 96;
        scale = std::clamp(float(dpiX) / 96.f, 1.f, 3.f);

        const float totalW = kCardW + kShadowPad * 2.f;
        const float totalH = cardHeightFor(state.windowHidden) + kShadowPad * 2.f;
        pxW = int(std::lround(totalW * scale));
        pxH = int(std::lround(totalH * scale));
        const int padPx = int(std::lround(kShadowPad * scale));
        const int gapPx = int(std::lround(8.f * scale));

        MONITORINFO mi{sizeof(mi)};
        RECT work{0, 0, 1920, 1080};
        if (GetMonitorInfoW(mon, &mi)) work = mi.rcWork;

        // Place neatly above/beside the tray icon inside the work area.
        int x = anchor.x - pxW / 2;
        int y = anchor.y - pxH + padPx - gapPx;
        if (y + padPx < work.top) y = anchor.y - padPx + gapPx;
        x = std::clamp(x, int(work.left) - padPx + gapPx, int(work.right) - pxW + padPx - gapPx);
        y = std::clamp(y, int(work.top) - padPx + gapPx, int(work.bottom) - pxH + padPx - gapPx);
        pos = {x, y};

        if (!hwnd) {
            hwnd = CreateWindowExW(kExStyle, kClassName, L"", WS_POPUP,
                                   pos.x, pos.y, pxW, pxH, nullptr, nullptr,
                                   GetModuleHandleW(nullptr), this);
            if (!hwnd) return;
        }
        shown = true;
        paint();
        SetWindowPos(hwnd, HWND_TOPMOST, pos.x, pos.y, pxW, pxH, SWP_SHOWWINDOW);
        SetForegroundWindow(hwnd);
        SetFocus(hwnd);
    }

    void closeWindow() {
        shown = false;
        draggingVol = false;
        hover = HitId::None;
        pressed = HitId::None;
        if (hwnd && GetCapture() == hwnd) ReleaseCapture();
        if (hwnd && IsWindowVisible(hwnd)) ShowWindow(hwnd, SW_HIDE);
    }

    void paint() {
        if (!hwnd || !shown || pxW <= 0 || pxH <= 0) return;
        Surface surface(pxW, pxH);
        if (!surface.pixels) return;
        {
            Graphics g(surface.dc);
            renderPanel(g, state, scale, hover, pressed, draggingVol);
        }
        POINT src{0, 0};
        SIZE size{pxW, pxH};
        BLENDFUNCTION blend{AC_SRC_OVER, 0, 255, AC_SRC_ALPHA};
        UpdateLayeredWindow(hwnd, nullptr, &pos, &size, surface.dc, &src, 0, &blend, ULW_ALPHA);
    }

    LRESULT handleMessage(UINT msg, WPARAM w, LPARAM l) {
        switch (msg) {
        case WM_ACTIVATE:
            if (LOWORD(w) == WA_INACTIVE && shown) closeWindow();
            return 0;
        case WM_KEYDOWN:
            if (w == VK_ESCAPE) {
                closeWindow();
                return 0;
            }
            break;
        case WM_MOUSEMOVE: {
            if (!trackingLeave) {
                TRACKMOUSEEVENT tme{sizeof(tme), TME_LEAVE, hwnd, 0};
                TrackMouseEvent(&tme);
                trackingLeave = true;
            }
            const float lx = float(GET_X_LPARAM(l)) / scale;
            const float ly = float(GET_Y_LPARAM(l)) / scale;
            if (draggingVol) {
                setVolumeFromX(lx);
                return 0;
            }
            const Layout lay(state.windowHidden);
            const HitId nextHover = lay.hitTest(lx, ly, state.windowHidden);
            if (nextHover != hover) {
                hover = nextHover;
                paint();
            }
            return 0;
        }
        case WM_SETCURSOR:
            if (LOWORD(l) == HTCLIENT) {
                SetCursor(LoadCursorW(nullptr, hover != HitId::None ? IDC_HAND : IDC_ARROW));
                return TRUE;
            }
            break;
        case WM_MOUSELEAVE:
            trackingLeave = false;
            if (!draggingVol && hover != HitId::None) {
                hover = HitId::None;
                paint();
            }
            return 0;
        case WM_MOUSEWHEEL: {
            const int delta = GET_WHEEL_DELTA_WPARAM(w);
            const double step = (delta > 0 ? 0.05 : -0.05);
            const double nextVol = std::clamp(state.volume + step, 0.0, 1.0);
            if (nextVol > 0.01) beforeMute = nextVol;
            state.volume = nextVol;
            push(TrayPanelAction::Kind::SetVolume, nextVol);
            paint();
            return 0;
        }
        case WM_LBUTTONDOWN: {
            const float lx = float(GET_X_LPARAM(l)) / scale;
            const float ly = float(GET_Y_LPARAM(l)) / scale;
            const Layout lay(state.windowHidden);
            const HitId hit = lay.hitTest(lx, ly, state.windowHidden);
            pressed = hit;
            hover = hit;
            if (hit == HitId::VolumeTrack) {
                draggingVol = true;
                SetCapture(hwnd);
                setVolumeFromX(lx);
                return 0;
            }
            if (hit != HitId::None) SetCapture(hwnd);
            paint();
            return 0;
        }
        case WM_RBUTTONUP: {
            const float lx = float(GET_X_LPARAM(l)) / scale;
            const float ly = float(GET_Y_LPARAM(l)) / scale;
            const Layout lay(state.windowHidden);
            if (lay.hitTest(lx, ly, state.windowHidden) == HitId::DesktopLyrics && state.desktopLyrics) {
                state.desktopLyricLocked = !state.desktopLyricLocked;
                push(TrayPanelAction::Kind::ToggleDesktopLyricsLock);
                paint();
            }
            return 0;
        }
        case WM_LBUTTONUP: {
            const float lx = float(GET_X_LPARAM(l)) / scale;
            const float ly = float(GET_Y_LPARAM(l)) / scale;
            // Snapshot state before ReleaseCapture(), which synchronously dispatches WM_CAPTURECHANGED.
            const HitId wasPressed = pressed;
            const bool wasDraggingVol = draggingVol;
            pressed = HitId::None;
            draggingVol = false;
            if (GetCapture() == hwnd) ReleaseCapture();
            if (wasDraggingVol) {
                setVolumeFromX(lx);
                return 0;
            }
            const Layout lay(state.windowHidden);
            const HitId released = lay.hitTest(lx, ly, state.windowHidden);
            const HitId clicked = (released == wasPressed) ? released : HitId::None;
            hover = released;
            switch (clicked) {
            case HitId::Header:
                push(TrayPanelAction::Kind::Restore);
                closeWindow();
                return 0;
            case HitId::Play:
                if (state.hasTrack) {
                    state.playing = !state.playing;
                    push(TrayPanelAction::Kind::TogglePlay);
                }
                break;
            case HitId::Prev:
                if (state.hasTrack) push(TrayPanelAction::Kind::Prev);
                break;
            case HitId::Next:
                if (state.hasTrack) push(TrayPanelAction::Kind::Next);
                break;
            case HitId::Mode:
                push(TrayPanelAction::Kind::CycleMode);
                break;
            case HitId::Mute: {
                double nextVol = state.volume > 0.001 ? 0.0 : (beforeMute > 0.01 ? beforeMute : 0.7);
                if (state.volume > 0.001) beforeMute = state.volume;
                state.volume = nextVol;
                push(TrayPanelAction::Kind::SetVolume, nextVol);
                break;
            }
            case HitId::DesktopLyrics:
                state.desktopLyrics = !state.desktopLyrics;
                push(TrayPanelAction::Kind::ToggleDesktopLyrics);
                break;
            case HitId::ToggleWindow:
                push(TrayPanelAction::Kind::Restore);
                closeWindow();
                return 0;
            case HitId::Exit:
                push(TrayPanelAction::Kind::Exit);
                closeWindow();
                return 0;
            default:
                break;
            }
            paint();
            return 0;
        }
        case WM_CAPTURECHANGED:
            draggingVol = false;
            pressed = HitId::None;
            paint();
            return 0;
        case WM_DESTROY:
            hwnd = nullptr;
            shown = false;
            return 0;
        }
        return DefWindowProcW(hwnd, msg, w, l);
    }

    static LRESULT CALLBACK wndProc(HWND h, UINT msg, WPARAM w, LPARAM l) {
        Impl* self = reinterpret_cast<Impl*>(GetWindowLongPtrW(h, GWLP_USERDATA));
        if (msg == WM_NCCREATE) {
            auto* cs = reinterpret_cast<CREATESTRUCTW*>(l);
            self = static_cast<Impl*>(cs->lpCreateParams);
            self->hwnd = h;
            SetWindowLongPtrW(h, GWLP_USERDATA, reinterpret_cast<LONG_PTR>(self));
            return TRUE;
        }
        return self ? self->handleMessage(msg, w, l) : DefWindowProcW(h, msg, w, l);
    }
};

TrayPanel::TrayPanel(HWND owner) : impl_(std::make_unique<Impl>(owner)) {}
TrayPanel::~TrayPanel() = default;

void TrayPanel::open(POINT anchor, const TrayPanelState& state) {
    impl_->openAt(anchor, state);
}

void TrayPanel::update(const TrayPanelState& state) {
    if (!impl_->shown) return;
    TrayPanelState next = state;
    if (impl_->draggingVol) next.volume = impl_->state.volume;
    if (next == impl_->state) return;
    impl_->state = std::move(next);
    if (impl_->state.volume > 0.01) impl_->beforeMute = impl_->state.volume;
    impl_->paint();
}

void TrayPanel::close() {
    impl_->closeWindow();
}

bool TrayPanel::visible() const {
    return impl_->shown;
}

TrayPanelAction TrayPanel::takeAction() {
    if (impl_->actions.empty()) return {};
    auto a = impl_->actions.front();
    impl_->actions.pop_front();
    return a;
}

bool TrayPanelOfflineTest(const wchar_t* pngPath) {
    ULONG_PTR token{};
    GdiplusStartupInput in;
    if (GdiplusStartup(&token, &in, nullptr) != Ok) return false;
    struct Guard { ULONG_PTR t; ~Guard() { GdiplusShutdown(t); } } guard{token};

    TrayPanelState s;
    s.title = "海边日落";
    s.artist = "NeteaseMusic";
    s.hasTrack = true;
    s.playing = true;
    s.volume = 0.64;
    s.accentRgb = 0xff7697;
    s.desktopLyrics = true;
    s.desktopLyricLocked = true;
    s.windowHidden = true;

    const float z = 1.5f;
    const int w = int(std::lround((kCardW + kShadowPad * 2.f) * z));
    const int h = int(std::lround((cardHeightFor(s.windowHidden) + kShadowPad * 2.f) * z));
    Surface surface(w, h);
    if (!surface.pixels) return false;
    {
        Graphics g(surface.dc);
        renderPanel(g, s, z, HitId::Play, HitId::None, false);
    }
    const Layout lay(true);
    if (lay.hitTest(lay.playBtn.midX(), lay.playBtn.midY(), true) != HitId::Play) return false;
    if (lay.hitTest(lay.volHit.midX(), lay.volHit.midY(), true) != HitId::VolumeTrack) return false;
    if (lay.hitTest(lay.lyricsBtn.midX(), lay.lyricsBtn.midY(), true) != HitId::DesktopLyrics) return false;
    if (lay.hitTest(lay.restoreRow.midX(), lay.restoreRow.midY(), true) != HitId::ToggleWindow) return false;
    if (lay.hitTest(lay.exitRow.midX(), lay.exitRow.midY(), true) != HitId::Exit) return false;
    const Layout compactLay(false);
    if (compactLay.hitTest(compactLay.exitRow.midX(), compactLay.exitRow.midY(), false) != HitId::Exit) return false;

    // Exercise real WM_LBUTTONDOWN / WM_LBUTTONUP click dispatch including SetCapture/ReleaseCapture.
    {
        TrayPanel panel(nullptr);
        auto& impl = *panel.impl_;
        impl.state = s;
        impl.scale = 1.f;
        impl.shown = true;
        impl.hwnd = CreateWindowExW(WS_EX_TOOLWINDOW | WS_EX_NOACTIVATE, kClassName, L"", WS_POPUP,
                                    -32000, -32000, int(kCardW + kShadowPad * 2.f), int(cardHeightFor(true) + kShadowPad * 2.f),
                                    nullptr, nullptr, GetModuleHandleW(nullptr), &impl);
        if (!impl.hwnd) {
            if (!impl.init()) return false;
            impl.hwnd = CreateWindowExW(WS_EX_TOOLWINDOW | WS_EX_NOACTIVATE, kClassName, L"", WS_POPUP,
                                        -32000, -32000, int(kCardW + kShadowPad * 2.f), int(cardHeightFor(true) + kShadowPad * 2.f),
                                        nullptr, nullptr, GetModuleHandleW(nullptr), &impl);
        }
        if (!impl.hwnd) return false;
        auto clickBox = [&](const Box& b) {
            const LPARAM pt = MAKELPARAM(int(std::lround(b.midX())), int(std::lround(b.midY())));
            SendMessageW(impl.hwnd, WM_LBUTTONDOWN, MK_LBUTTON, pt);
            SendMessageW(impl.hwnd, WM_LBUTTONUP, 0, pt);
            return panel.takeAction().kind;
        };
        if (clickBox(lay.playBtn) != TrayPanelAction::Kind::TogglePlay) return false;
        if (clickBox(lay.prevBtn) != TrayPanelAction::Kind::Prev) return false;
        if (clickBox(lay.nextBtn) != TrayPanelAction::Kind::Next) return false;
        if (clickBox(lay.modeBtn) != TrayPanelAction::Kind::CycleMode) return false;
        if (clickBox(lay.muteBtn) != TrayPanelAction::Kind::SetVolume) return false;
        // Right-click on 词 toggles desktop lyric lock while active.
        const LPARAM lyricPt = MAKELPARAM(int(std::lround(lay.lyricsBtn.midX())), int(std::lround(lay.lyricsBtn.midY())));
        SendMessageW(impl.hwnd, WM_RBUTTONUP, 0, lyricPt);
        if (panel.takeAction().kind != TrayPanelAction::Kind::ToggleDesktopLyricsLock) return false;
        if (clickBox(lay.lyricsBtn) != TrayPanelAction::Kind::ToggleDesktopLyrics) return false;
        if (clickBox(lay.restoreRow) != TrayPanelAction::Kind::Restore) return false;
        impl.shown = true;
        if (clickBox(lay.exitRow) != TrayPanelAction::Kind::Exit) return false;
    }

    size_t opaque = 0;
    for (int i = 3; i < w * h * 4; i += 4) if (surface.pixels[i] > 200) ++opaque;
    if (opaque < size_t(w) * h / 4) return false;

    if (pngPath && *pngPath) {
        CLSID clsid{};
        if (encoderClsid(L"image/png", &clsid) < 0) return false;
        Bitmap bmp(w, h, w * 4, PixelFormat32bppPARGB, surface.pixels);
        if (bmp.Save(pngPath, &clsid, nullptr) != Ok) return false;
    }
    return true;
}

} // namespace music
