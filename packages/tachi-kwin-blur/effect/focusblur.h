/*
    Tachi Focus Blur: the wallpaper softly blurs while an app window has
    focus, and sharpens again when you go back to the desktop.

    SPDX-FileCopyrightText: 2026 The Tachi project
    SPDX-License-Identifier: GPL-2.0-or-later
*/
#pragma once

#include <effect/effect.h>
#include <opengl/glvertexbuffer.h>
#include <scene/item.h>

#include <QElapsedTimer>
#include <QHash>
#include <QSize>

#include <memory>
#include <unordered_map>
#include <vector>

namespace KWin
{

class GLFramebuffer;
class GLShader;
class ColorDescription;
class GLTexture;
class RenderView;

class TachiFocusBlurEffect : public Effect
{
    Q_OBJECT

public:
    TachiFocusBlurEffect();
    ~TachiFocusBlurEffect() override;

    static bool supported();

    void reconfigure(ReconfigureFlags flags) override;
    void prePaintScreen(ScreenPrePaintData &data) override;
    void prePaintWindow(RenderView *view, EffectWindow *w, WindowPrePaintData &data) override;
    void postPaintScreen() override;
    bool drawWindow(const RenderTarget &renderTarget, const RenderViewport &viewport, EffectWindow *w,
                    int mask, const Region &deviceRegion, WindowPaintData &data) override;
    bool isActive() const override;
    // KWin assumes any effect in use draws over everything, and then gives
    // up the mouse pointer's own layer and full-screen apps' direct way to
    // the screen. The wallpaper is marked instead (m_marks).
    bool blocksDirectScanout() const override;
    int requestedEffectChainPosition() const override;

private:
    // A blurred copy of one screen's wallpaper, made once and reused until
    // the wallpaper changes.
    struct Copy {
        std::shared_ptr<ColorDescription> colour; // of the picture it was taken from
        std::unique_ptr<GLTexture> texture[2];
        std::unique_ptr<GLFramebuffer> framebuffer[2];
        QSize size;
        bool stale = true;
        bool prepared = false; // this frame draws the whole wallpaper for it
    };
    // One for each view the wallpaper is drawn in: the screen itself and, say,
    // a recording of it can differ in scale, brightness and colours.
    using Copies = std::unordered_map<RenderView *, Copy>;

    void track(EffectWindow *w);
    void updateTarget();
    void updateMarks();
    bool remake(Copy &copy, const RenderTarget &renderTarget, const RenderViewport &viewport, const QRectF &box);
    void repaintDesktops();
    void makeStale(EffectWindow *w);

    QHash<EffectWindow *, std::shared_ptr<Copies>> m_copies; // one per screen's desktop
    std::unique_ptr<GLShader> m_passShader;
    std::unique_ptr<GLShader> m_drawShader;
    std::vector<GLVertex2D> m_vertices;
    // Tells KWin this effect draws on the wallpaper, while it does.
    std::unordered_map<EffectWindow *, ItemEffect> m_marks;
    QElapsedTimer m_clock;
    bool m_needWallpaper = false; // decided once per screen before visiting its windows
    RenderView *m_view = nullptr; // the one being painted; null between frames

    double m_level = 0.0; // 0 sharp, 1 fully blurred
    double m_target = 0.0;

    // Tunables, from kwinrc [Effect-tachifocusblur].
    int m_passes = 4; // more is softer; each runs once per wallpaper
    int m_durationMs = 120; // fade in or out
};

} // namespace KWin
