/*
    Tachi Blur: a soft blur behind chosen see-through app windows.

    What is behind the window is copied at a quarter of its size, then
    read back with a soft 5x5 spread, so the blur is wide but cheap. The
    window itself is then drawn on top as usual.

    The copy is kept and reused while nothing behind the window changes, so
    typing or scrolling in the window costs no new copy. When something
    behind it does change, the whole window is redrawn once and a fresh copy
    is taken.

    SPDX-FileCopyrightText: 2026 The Tachi project
    SPDX-License-Identifier: GPL-2.0-or-later
*/
#include "blur.h"

#include <core/rendertarget.h>
#include <core/renderviewport.h>
#include <effect/effecthandler.h>
#include <effect/effectwindow.h>
#include <opengl/glframebuffer.h>
#include <opengl/glshader.h>
#include <opengl/glshadermanager.h>
#include <opengl/gltexture.h>
#include <opengl/glvertexbuffer.h>

#include <KConfigGroup>
#include <KSharedConfig>

#include <QMatrix4x4>
#include <QVector2D>

#include <algorithm>
#include <cmath>

namespace KWin
{

// How much smaller the copy of what is behind is than the screen.
static constexpr int s_shrink = 4;

static const char s_vertex[] = R"(
uniform mat4 modelViewProjectionMatrix;
uniform mat4 localToUv;
in vec4 position;
in vec4 texcoord;
out vec2 local;
out vec2 uv;
void main()
{
    local = texcoord.xy;
    uv = (localToUv * vec4(texcoord.xy, 0.0, 1.0)).xy;
    gl_Position = modelViewProjectionMatrix * position;
}
)";

static const char s_fragment[] = R"(
uniform sampler2D sampler;
uniform vec2 texel;
uniform vec2 halfSize;
uniform float radius;
uniform float opacity;
in vec2 local;
in vec2 uv;
out vec4 fragColor;

void main()
{
    // Rounded corners, matching the window's.
    vec2 c = local - halfSize;
    vec2 q = abs(c) - halfSize + vec2(radius);
    float d = length(max(q, 0.0)) + min(max(q.x, q.y), 0.0) - radius;
    float alpha = clamp(0.5 - d, 0.0, 1.0) * opacity;
    if (alpha <= 0.0) {
        // Premultiplied blending: zero draws nothing. Not discard, which
        // turns off the GPU's hidden surface removal.
        fragColor = vec4(0.0);
        return;
    }

    // The 5x5 1-4-6-4-1 spread in 3x3 reads: linear filtering merges each
    // pair of neighbouring taps (1+4 at 1.2 texels out, weight 5).
    float o[3] = float[3](-1.2, 0.0, 1.2);
    float w[3] = float[3](5.0, 6.0, 5.0);
    vec3 sum = vec3(0.0);
    for (int y = 0; y < 3; ++y) {
        for (int x = 0; x < 3; ++x) {
            sum += texture(sampler, uv + vec2(o[x], o[y]) * texel).rgb * (w[x] * w[y]);
        }
    }
    fragColor = vec4(sum / 256.0 * alpha, alpha);
}
)";

TachiBlurEffect::TachiBlurEffect()
{
    m_clock.start();
    reconfigure(ReconfigureAll);
    connect(effects, &EffectsHandler::windowAdded, this, [this](EffectWindow *w) {
        watch(w);
        allChanged();
    });
    connect(effects, &EffectsHandler::windowDeleted, this, [this](EffectWindow *w) {
        m_windows.remove(w);
        m_copies.remove(w);
        allChanged();
    });
    connect(effects, &EffectsHandler::stackingOrderChanged, this, &TachiBlurEffect::allChanged);
    connect(effects, &EffectsHandler::desktopChanged, this, &TachiBlurEffect::allChanged);
    // Focus changes start short fades on the desktop (Tachi Focus Blur):
    // take a fresh copy every frame for a moment.
    connect(effects, &EffectsHandler::windowActivated, this, [this]() {
        m_retakeUntil = m_clock.elapsed() + 400;
    });
    const auto windows = effects->stackingOrder();
    for (EffectWindow *w : windows) {
        watch(w);
    }
}

void TachiBlurEffect::watch(EffectWindow *w)
{
    track(w);
    connect(w, &EffectWindow::windowDamaged, this, &TachiBlurEffect::behindChanged);
    connect(w, &EffectWindow::windowFrameGeometryChanged, this, &TachiBlurEffect::allChanged);
    // A minimised or hidden window draws nothing, so its copy of what is
    // behind it is freed (a few MB of graphics memory each); it is taken
    // again when the window comes back.
    const auto shownChanged = [this](EffectWindow *window) {
        if (window->isMinimized() || window->isHidden()) {
            m_copies.remove(window);
        }
        allChanged();
    };
    connect(w, &EffectWindow::windowHiddenChanged, this, shownChanged);
    connect(w, &EffectWindow::minimizedChanged, this, shownChanged);
    connect(w, &EffectWindow::windowOpacityChanged, this, &TachiBlurEffect::allChanged);
}

void TachiBlurEffect::allChanged()
{
    for (const auto &copy : std::as_const(m_copies)) {
        copy->stale = true;
    }
}

void TachiBlurEffect::behindChanged(EffectWindow *source)
{
    // Something redrew: only the windows it is behind need a new copy.
    if (m_copies.isEmpty()) {
        return;
    }
    const auto order = effects->stackingOrder();
    const qsizetype below = order.indexOf(source);
    const QRectF changed = source->expandedGeometry();
    for (auto it = m_copies.begin(); it != m_copies.end(); ++it) {
        EffectWindow *w = it.key();
        if (w == source || (*it)->stale) {
            continue;
        }
        if (order.indexOf(w) > below && changed.intersects(blurArea(w).adjusted(-m_reach, -m_reach, m_reach, m_reach))) {
            (*it)->stale = true;
        }
    }
}

bool TachiBlurEffect::mustRetake(EffectWindow *w) const
{
    const auto it = m_copies.constFind(w);
    return it == m_copies.cend() || (*it)->stale || m_clock.elapsed() < m_retakeUntil || effects->activeFullScreenEffect();
}

TachiBlurEffect::~TachiBlurEffect() = default;

bool TachiBlurEffect::supported()
{
    return effects->isOpenGLCompositing();
}

void TachiBlurEffect::reconfigure(ReconfigureFlags)
{
    const KConfigGroup group = KSharedConfig::openConfig(QStringLiteral("kwinrc"))->group(QStringLiteral("Effect-tachiblur"));
    m_apps = group.readEntry("Apps", QStringList{QStringLiteral("dolphin"), QStringLiteral("systemsettings")});
    m_strength = std::max(0.5, group.readEntry("Strength", 1.5));
    m_radius = std::max(0.0, group.readEntry("Radius", 6.0));
    // Two taps of m_strength copy texels each side, plus one texel for the
    // linear reads and one for the shrunk copy's edge; a copy texel is
    // s_shrink logical pixels at scale 1, the widest case.
    m_reach = int(std::ceil((2.0 * m_strength + 2.0) * s_shrink));
    m_windows.clear();
    m_copies.clear();
    const auto windows = effects->stackingOrder();
    for (EffectWindow *w : windows) {
        track(w);
    }
    effects->addRepaintFull();
}

void TachiBlurEffect::track(EffectWindow *w)
{
    if (!w->isNormalWindow() && !w->isDialog()) {
        return;
    }
    const QString app = w->windowClass();
    for (const QString &name : std::as_const(m_apps)) {
        if (app.contains(name, Qt::CaseInsensitive)) {
            m_windows.insert(w);
            w->addRepaintFull();
            return;
        }
    }
}

QRectF TachiBlurEffect::blurArea(EffectWindow *w) const
{
    return QRectF(w->frameGeometry());
}

void TachiBlurEffect::prePaintScreen(ScreenPrePaintData &data)
{
    // A new copy is taken from the whole window and the blur's reach
    // around it, so when one is due and the window is being redrawn at all,
    // redraw all of it once. While the copy is still good, only what
    // changed is redrawn, read from the kept copy.
    for (EffectWindow *w : std::as_const(m_windows)) {
        if (!w->isVisible() || w->isDeleted() || w->opacity() >= 1.0 || !mustRetake(w)) {
            continue;
        }
        const Rect area(blurArea(w).adjusted(-m_reach, -m_reach, m_reach, m_reach).toAlignedRect());
        if (data.paint.intersects(Region(area)) && !data.paint.contains(area)) {
            data.paint += Region(area);
        }
    }
    effects->prePaintScreen(data);
}

void TachiBlurEffect::prePaintWindow(RenderView *view, EffectWindow *w, WindowPrePaintData &data)
{
    if (m_windows.contains(w) && w->opacity() < 1.0) {
        data.setTranslucent();
    }
    effects->prePaintWindow(view, w, data);
}

bool TachiBlurEffect::isActive() const
{
    return !m_windows.isEmpty() && !effects->isScreenLocked();
}

int TachiBlurEffect::requestedEffectChainPosition() const
{
    return 20;
}

bool TachiBlurEffect::drawWindow(const RenderTarget &renderTarget, const RenderViewport &viewport, EffectWindow *w,
                                 int mask, const Region &deviceRegion, WindowPaintData &data)
{
    // Only see-through windows of the chosen apps get a blur.
    if (!m_windows.contains(w) || data.opacity() <= 0.0 || data.opacity() >= 1.0 || !effects->isOpenGLCompositing()) {
        return effects->drawWindow(renderTarget, viewport, w, mask, deviceRegion, data);
    }

    if (!m_shader) {
        m_shader = ShaderManager::instance()->generateCustomShader(ShaderTrait::MapTexture, QByteArray(s_vertex), QByteArray(s_fragment));
        if (!m_shader) {
            return effects->drawWindow(renderTarget, viewport, w, mask, deviceRegion, data);
        }
    }

    const QRectF box = blurArea(w);
    const QRectF screen = viewport.renderRect();
    const QRect sample = box.adjusted(-m_reach, -m_reach, m_reach, m_reach).intersected(screen).toAlignedRect();
    if (sample.isEmpty()) {
        return effects->drawWindow(renderTarget, viewport, w, mask, deviceRegion, data);
    }
    const double scale = viewport.scale();
    const double small = scale / s_shrink;

    // Only draw where this frame repaints.
    const Region paintArea = viewport.mapFromDeviceCoordinatesAligned(deviceRegion);
    const Region drawn = Region(Rect(box.toAlignedRect())).intersected(paintArea);
    m_vertices.clear();
    for (const Rect &r : drawn.rects()) {
        const QRectF q = QRect(r);
        const QPointF a = q.topLeft() - box.topLeft();
        const QPointF b = q.bottomRight() - box.topLeft();
        const QRectF p(q.left() * scale, q.top() * scale, q.width() * scale, q.height() * scale);
        const GLVertex2D tl{QVector2D(p.left(), p.top()), QVector2D(a.x(), a.y())};
        const GLVertex2D tr{QVector2D(p.right(), p.top()), QVector2D(b.x(), a.y())};
        const GLVertex2D bl{QVector2D(p.left(), p.bottom()), QVector2D(a.x(), b.y())};
        const GLVertex2D br{QVector2D(p.right(), p.bottom()), QVector2D(b.x(), b.y())};
        m_vertices.insert(m_vertices.end(), {tl, tr, bl, tr, br, bl});
    }
    if (m_vertices.empty()) {
        return effects->drawWindow(renderTarget, viewport, w, mask, deviceRegion, data);
    }

    // This window's kept copy of what is behind it; taken again only when
    // that changed (or the window moved or resized).
    std::shared_ptr<Copy> &slot = m_copies[w];
    if (!slot) {
        slot = std::make_shared<Copy>();
    }
    Copy &copy = *slot;
    const QSize needed(std::max(1, int(std::ceil(sample.width() * small))), std::max(1, int(std::ceil(sample.height() * small))));
    const bool retake = copy.stale || copy.sample != sample || copy.scale != scale || !copy.texture
        || m_clock.elapsed() < m_retakeUntil || effects->activeFullScreenEffect();
    if (retake) {
        if (!copy.texture || copy.texture->size() != needed) {
            copy.framebuffer.reset();
            copy.texture = GLTexture::allocate(GL_RGBA8, needed);
            if (!copy.texture) {
                m_copies.remove(w);
                return effects->drawWindow(renderTarget, viewport, w, mask, deviceRegion, data);
            }
            copy.texture->setFilter(GL_LINEAR);
            copy.texture->setWrapMode(GL_CLAMP_TO_EDGE);
            copy.framebuffer = std::make_unique<GLFramebuffer>(copy.texture.get());
        }
        if (!copy.framebuffer->valid()
            || !copy.framebuffer->blitFromRenderTarget(renderTarget, viewport, Rect(sample), Rect(QRect(QPoint(0, 0), needed)))) {
            copy.stale = true;
            return effects->drawWindow(renderTarget, viewport, w, mask, deviceRegion, data);
        }
        // Good only if the whole area was redrawn this frame.
        const Region paintedArea = viewport.mapFromDeviceCoordinatesAligned(deviceRegion);
        copy.stale = !paintedArea.contains(Rect(sample));
        copy.sample = sample;
        copy.scale = scale;
    }
    GLTexture *texture = copy.texture.get();

    // Window-local point -> place in the small copy.
    const QSize textureSize = texture->size();
    QMatrix4x4 localToUv = texture->matrix(NormalizedCoordinates);
    localToUv.scale(float(small / textureSize.width()), float(small / textureSize.height()));
    localToUv.translate(float(box.left() - sample.left()), float(box.top() - sample.top()));

    GLVertexBuffer *vbo = GLVertexBuffer::streamingBuffer();
    vbo->reset();
    vbo->setVertices(m_vertices);

    ShaderBinder binder(m_shader.get());
    GLShader *shader = binder.shader();
    shader->setUniform(GLShader::Mat4Uniform::ModelViewProjectionMatrix, viewport.projectionMatrix());
    shader->setUniform("localToUv", localToUv);
    shader->setUniform("texel", QVector2D(m_strength / textureSize.width(), m_strength / textureSize.height()));
    shader->setUniform("halfSize", QVector2D(box.width() * 0.5, box.height() * 0.5));
    shader->setUniform("radius", float(std::min(m_radius, std::min(box.width(), box.height()) / 2.0)));
    // The blur sits fully under the window; the window's own see-through
    // level decides how much of it shows.
    shader->setUniform("opacity", 1.0f);
    shader->setUniform("sampler", 0);

    glEnable(GL_BLEND);
    glBlendFunc(GL_ONE, GL_ONE_MINUS_SRC_ALPHA);
    texture->bind();
    vbo->render(GL_TRIANGLES);
    texture->unbind();
    glDisable(GL_BLEND);

    return effects->drawWindow(renderTarget, viewport, w, mask, deviceRegion, data);
}

} // namespace KWin
