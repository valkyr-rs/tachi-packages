/*
    Tachi Blur: a soft blur behind chosen see-through app windows.

    SPDX-FileCopyrightText: 2026 The Tachi project
    SPDX-License-Identifier: GPL-2.0-or-later
*/
#pragma once

#include <effect/effect.h>
#include <opengl/glvertexbuffer.h>
#include <scene/item.h>

#include <QHash>
#include <QSet>
#include <QStringList>

#include <memory>
#include <unordered_map>
#include <vector>

namespace KWin
{

class GLFramebuffer;
class ColorDescription;
class GLShader;
class GLTexture;

class TachiBlurEffect : public Effect
{
    Q_OBJECT

public:
    TachiBlurEffect();
    ~TachiBlurEffect() override;

    static bool supported();

    void reconfigure(ReconfigureFlags flags) override;
    void prePaintScreen(ScreenPrePaintData &data) override;
    void prePaintWindow(RenderView *view, EffectWindow *w, WindowPrePaintData &data) override;
    bool drawWindow(const RenderTarget &renderTarget, const RenderViewport &viewport, EffectWindow *w,
                    int mask, const Region &deviceRegion, WindowPaintData &data) override;
    bool isActive() const override;
    // KWin assumes any effect in use draws over everything, and then gives
    // up the mouse pointer's own layer and full-screen apps' direct way to
    // the screen. The blurred windows are marked instead (m_marks).
    bool blocksDirectScanout() const override;
    int requestedEffectChainPosition() const override;

private:
    // The copy of what is behind one window, kept until that changes: as
    // taken, and softened. The window is drawn over the soft one.
    struct Copy {
        std::unique_ptr<GLTexture> taken;
        std::unique_ptr<GLTexture> soft;
        std::unique_ptr<GLFramebuffer> takenBuffer;
        std::unique_ptr<GLFramebuffer> softBuffer;
        QRect sample; // screen area it was taken from
        double scale = 0.0;
        std::shared_ptr<ColorDescription> colour; // of the picture it was taken from
        bool stale = true;
    };

    void track(EffectWindow *w);
    bool eventFilter(QObject *watched, QEvent *event) override;
    void watch(EffectWindow *w);
    void mark(EffectWindow *w);
    void dropCopy(EffectWindow *w);
    void behindChanged(EffectWindow *source);
    void invalidateCopies();
    void allChanged();
    bool mustRetake(EffectWindow *w) const;
    QRectF blurArea(EffectWindow *w) const;
    bool retake(Copy &copy, const RenderTarget &renderTarget, const RenderViewport &viewport, const QRect &sample, const QSize &size);

    QSet<EffectWindow *> m_windows;
    QHash<EffectWindow *, qsizetype> m_stackPositions;
    QStringList m_apps; // matched against the window's app id
    std::unique_ptr<GLShader> m_shader;
    std::unique_ptr<GLShader> m_passShader;
    QHash<EffectWindow *, std::shared_ptr<Copy>> m_copies;
    std::vector<GLVertex2D> m_vertices;
    // Tells KWin which windows this effect draws behind, so it keeps what is
    // under them in the picture the blur is copied from.
    std::unordered_map<EffectWindow *, ItemEffect> m_marks;

    // Tunables, from kwinrc [Effect-tachiblur].
    double m_strength = 1.5; // spread of the blur
    double m_radius = 6.0; // window corner rounding, in pixels
    int m_reach = 20; // how far the blur reads, in logical pixels (worst case, scale 1)
};

} // namespace KWin
