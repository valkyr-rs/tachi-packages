/*
    Tachi Focus Blur: the wallpaper softly blurs while an app window has
    focus, and sharpens again when you go back to the desktop.

    Made to cost next to nothing. The blur is worked out once, on a copy of
    the wallpaper an eighth of the screen's size, and kept; it is only made
    again when the wallpaper itself changes. Each frame then just lays that
    copy over the wallpaper, fading it in or out over a short moment. With
    no app focused the effect is switched off entirely.

    SPDX-FileCopyrightText: 2026 The Tachi project
    SPDX-License-Identifier: GPL-2.0-or-later
*/
#include "focusblur.h"
#include "focusstate.h"

#include <core/colorspace.h>
#include <core/rendertarget.h>
#include <core/renderviewport.h>
#include <effect/effecthandler.h>
#include <effect/effectwindow.h>
#include <opengl/glframebuffer.h>
#include <opengl/glshader.h>
#include <opengl/glshadermanager.h>
#include <opengl/gltexture.h>
#include <scene/scene.h>
#include <scene/windowitem.h>

#include <KConfigGroup>
#include <KSharedConfig>

#include <QMatrix4x4>
#include <QVariant>
#include <QVector2D>

#include <algorithm>
#include <cmath>

namespace KWin
{

// Two colour descriptions are often equal without being the same one.
static bool sameColour(const std::shared_ptr<ColorDescription> &a, const std::shared_ptr<ColorDescription> &b)
{
    return a.get() == b.get() || (a && b && *a == *b);
}

// The copy is this many times smaller than the screen, each way.
static constexpr int s_shrink = 8;

// One blur pass over the whole copy: the four diagonal neighbours at a
// growing distance, plus the middle (a Kawase blur; a few passes look like
// a wide, smooth blur for very little work).
static const char s_passVertex[] = R"(
uniform mat4 modelViewProjectionMatrix;
in vec4 position;
in vec4 texcoord;
out vec2 uv;
void main()
{
    uv = texcoord.xy;
    gl_Position = modelViewProjectionMatrix * position;
}
)";

static const char s_passFragment[] = R"(
uniform sampler2D sampler;
uniform vec2 offset;
in vec2 uv;
out vec4 fragColor;
void main()
{
    vec4 sum = texture(sampler, uv) * 0.2;
    sum += texture(sampler, uv + vec2(offset.x, offset.y)) * 0.2;
    sum += texture(sampler, uv + vec2(-offset.x, offset.y)) * 0.2;
    sum += texture(sampler, uv + vec2(offset.x, -offset.y)) * 0.2;
    sum += texture(sampler, uv + vec2(-offset.x, -offset.y)) * 0.2;
    fragColor = sum;
}
)";

// Laying the blurred copy over the wallpaper, smoothly enlarged.
static const char s_drawVertex[] = R"(
uniform mat4 modelViewProjectionMatrix;
uniform mat4 localToUv;
in vec4 position;
in vec4 texcoord;
out vec2 uv;
void main()
{
    uv = (localToUv * vec4(texcoord.xy, 0.0, 1.0)).xy;
    gl_Position = modelViewProjectionMatrix * position;
}
)";

static const char s_drawFragment[] = R"(
uniform sampler2D sampler;
uniform vec2 texel;
uniform float level;
in vec2 uv;
out vec4 fragColor;
void main()
{
    vec3 c = texture(sampler, uv + vec2(texel.x, texel.y)).rgb
        + texture(sampler, uv + vec2(-texel.x, texel.y)).rgb
        + texture(sampler, uv + vec2(texel.x, -texel.y)).rgb
        + texture(sampler, uv + vec2(-texel.x, -texel.y)).rgb;
    fragColor = vec4(c * 0.25 * level, level);
}
)";

TachiFocusBlurEffect::TachiFocusBlurEffect()
{
    reconfigure(ReconfigureAll);
    connect(effects, &EffectsHandler::windowAdded, this, &TachiFocusBlurEffect::track);
    // KWin has its graphics context ready while painting, not in these.
    connect(effects, &EffectsHandler::windowDeleted, this, [this](EffectWindow *w) {
        if (m_copies.contains(w)) {
            effects->makeOpenGLContextCurrent();
            m_copies.remove(w);
        }
        m_marks.erase(w);
    });
    connect(effects, &EffectsHandler::viewRemoved, this, [this](RenderView *view) {
        effects->makeOpenGLContextCurrent();
        for (const auto &copies : std::as_const(m_copies)) {
            copies->erase(view);
        }
        if (m_view == view) {
            m_view = nullptr;
        }
    });
    connect(effects, &EffectsHandler::windowActivated, this, &TachiFocusBlurEffect::updateTarget);
    const auto windows = effects->stackingOrder();
    for (EffectWindow *w : windows) {
        track(w);
    }
    m_clock.start();
    updateTarget();
    m_level = m_target;
    updateMarks();
    effects->setProperty(wallpaperLevelProperty, m_level);
}

TachiFocusBlurEffect::~TachiFocusBlurEffect()
{
    if (effects) {
        effects->setProperty(wallpaperLevelProperty, QVariant());
    }
}

bool TachiFocusBlurEffect::supported()
{
    return effects->isOpenGLCompositing();
}

void TachiFocusBlurEffect::reconfigure(ReconfigureFlags)
{
    const KConfigGroup group = KSharedConfig::openConfig(QStringLiteral("kwinrc"))->group(QStringLiteral("Effect-tachifocusblur"));
    m_passes = std::clamp(group.readEntry("Passes", 4), 1, 8);
    m_durationMs = std::clamp(group.readEntry("Duration", 120), 0, 1000);
    for (auto it = m_copies.cbegin(); it != m_copies.cend(); ++it) {
        makeStale(it.key());
    }
    repaintDesktops();
}

void TachiFocusBlurEffect::track(EffectWindow *w)
{
    if (!w->isDesktop()) {
        return;
    }
    m_copies.insert(w, std::make_shared<Copies>());
    updateMarks();
    // The wallpaper changed (or the desktop redrew): make the copy again,
    // but only when it is next shown blurred.
    connect(w, &EffectWindow::windowDamaged, this, [this, w]() {
        makeStale(w);
    });
    connect(w, &EffectWindow::windowFrameGeometryChanged, this, [this, w]() {
        makeStale(w);
    });
}

void TachiFocusBlurEffect::makeStale(EffectWindow *w)
{
    if (const auto it = m_copies.constFind(w); it != m_copies.cend()) {
        for (auto &[view, copy] : **it) {
            copy.stale = true;
        }
    }
}

void TachiFocusBlurEffect::updateTarget()
{
    // The launcher and tray pop-ups open over what is there; they are not a
    // return to the desktop. Leave the wallpaper as it is until they close,
    // instead of redrawing it (and the blur behind Dolphin and Settings)
    // through two fades.
    const EffectWindow *active = effects->activeWindow();
    if (active && active->isAppletPopup()) {
        return;
    }
    const double target = wantsWallpaperBlur() ? 1.0 : 0.0;
    if (target != m_target) {
        m_target = target;
        m_clock.restart();
        updateMarks();
        repaintDesktops();
    }
}

void TachiFocusBlurEffect::updateMarks()
{
    if (m_level <= 0.0 && m_target <= 0.0) {
        m_marks.clear();
        return;
    }
    for (auto it = m_copies.cbegin(); it != m_copies.cend(); ++it) {
        if (WindowItem *item = it.key()->windowItem()) {
            m_marks.try_emplace(it.key(), item);
        }
    }
}

void TachiFocusBlurEffect::repaintDesktops()
{
    for (auto it = m_copies.cbegin(); it != m_copies.cend(); ++it) {
        it.key()->addRepaintFull();
    }
}

bool TachiFocusBlurEffect::isActive() const
{
    return (m_level > 0.0 || m_target > 0.0) && !m_copies.isEmpty() && !effects->isScreenLocked();
}

bool TachiFocusBlurEffect::blocksDirectScanout() const
{
    return false;
}

int TachiFocusBlurEffect::requestedEffectChainPosition() const
{
    // Before everything else draws on the desktop.
    return 10;
}

void TachiFocusBlurEffect::prePaintScreen(ScreenPrePaintData &data)
{
    // Move the fade along.
    if (m_level != m_target) {
        const double step = m_durationMs > 0 ? double(m_clock.restart()) / m_durationMs : 1.0;
        const double next = m_target > m_level ? std::min(m_target, m_level + step) : std::max(m_target, m_level - step);
        if (next != m_level) {
            m_level = next;
            updateMarks();
            effects->setProperty(wallpaperLevelProperty, m_level);
        }
    }
    // A copy is made from the whole wallpaper, so repaint it all when one
    // is due: also during the fade back to sharp, which still shows it.
    m_view = data.view;
    m_needWallpaper = false;
    if (m_view && (m_level > 0.0 || m_target > 0.0)) {
        const QRectF shown = m_view->viewport();
        for (auto it = m_copies.cbegin(); it != m_copies.cend(); ++it) {
            const QRectF box = it.key()->frameGeometry();
            if (it.key()->isDeleted() || !it.key()->isVisible() || !box.intersects(shown)) {
                continue;
            }
            Copy &copy = (**it)[m_view];
            copy.prepared = copy.stale;
            if (copy.stale) {
                m_needWallpaper = true;
                data.paint += Region(Rect(box.toAlignedRect()));
            }
        }
    }
    effects->prePaintScreen(data);
}

void TachiFocusBlurEffect::prePaintWindow(RenderView *view, EffectWindow *w, WindowPrePaintData &data)
{
    // While a copy is due, nothing may hide part of the wallpaper from the
    // drawing (windows count as see-through for that one frame).
    if (m_needWallpaper && !w->isDesktop()) {
        data.setTranslucent();
    }
    effects->prePaintWindow(view, w, data);
}

void TachiFocusBlurEffect::postPaintScreen()
{
    if (m_level != m_target) {
        repaintDesktops();
    }
    m_view = nullptr;
    effects->postPaintScreen();
}

bool TachiFocusBlurEffect::remake(Copy &copy, const RenderTarget &renderTarget, const RenderViewport &viewport, const QRectF &box)
{
    const double small = viewport.scale() / s_shrink;
    const QSize size(std::max(1, int(std::ceil(box.width() * small))), std::max(1, int(std::ceil(box.height() * small))));
    if (copy.size != size || !copy.texture[0]) {
        for (int i = 0; i < 2; ++i) {
            copy.framebuffer[i].reset();
            copy.texture[i] = GLTexture::allocate(GL_RGBA8, size);
            if (!copy.texture[i]) {
                return false;
            }
            copy.texture[i]->setFilter(GL_LINEAR);
            copy.texture[i]->setWrapMode(GL_CLAMP_TO_EDGE);
            copy.framebuffer[i] = std::make_unique<GLFramebuffer>(copy.texture[i].get());
        }
        copy.size = size;
    }
    if (!copy.framebuffer[0]->valid() || !copy.framebuffer[1]->valid()
        || !copy.framebuffer[0]->blitFromRenderTarget(renderTarget, viewport, Rect(box.toAlignedRect()), Rect(QRect(QPoint(0, 0), size)))) {
        return false;
    }

    if (!m_passShader) {
        m_passShader = ShaderManager::instance()->generateCustomShader(ShaderTrait::MapTexture, QByteArray(s_passVertex), QByteArray(s_passFragment));
        if (!m_passShader) {
            return false;
        }
    }
    const float w = size.width();
    const float h = size.height();
    const std::vector<GLVertex2D> quad{
        {QVector2D(0, 0), QVector2D(0, 0)}, {QVector2D(w, 0), QVector2D(1, 0)}, {QVector2D(0, h), QVector2D(0, 1)},
        {QVector2D(w, 0), QVector2D(1, 0)}, {QVector2D(w, h), QVector2D(1, 1)}, {QVector2D(0, h), QVector2D(0, 1)},
    };
    QMatrix4x4 projection;
    projection.ortho(0, w, 0, h, -1, 1);

    ShaderBinder binder(m_passShader.get());
    GLShader *shader = binder.shader();
    shader->setUniform(GLShader::Mat4Uniform::ModelViewProjectionMatrix, projection);
    shader->setUniform("sampler", 0);
    GLVertexBuffer *vbo = GLVertexBuffer::streamingBuffer();
    // Back and forth between the two textures; each pass reaches further.
    // An even number of passes ends in texture 0.
    const int passes = m_passes + (m_passes % 2);
    for (int i = 0; i < passes; ++i) {
        const int from = i % 2;
        const int to = 1 - from;
        const float reach = 0.5f + i;
        shader->setUniform("offset", QVector2D(reach / w, reach / h));
        GLFramebuffer::pushFramebuffer(copy.framebuffer[to].get());
        vbo->reset();
        vbo->setVertices(quad);
        copy.texture[from]->bind();
        vbo->render(GL_TRIANGLES);
        copy.texture[from]->unbind();
        GLFramebuffer::popFramebuffer();
    }
    copy.stale = false;
    copy.prepared = false;
    copy.colour = renderTarget.colorDescription();
    return true;
}

bool TachiFocusBlurEffect::drawWindow(const RenderTarget &renderTarget, const RenderViewport &viewport, EffectWindow *w,
                                      int mask, const Region &deviceRegion, WindowPaintData &data)
{
    const bool drawn = effects->drawWindow(renderTarget, viewport, w, mask, deviceRegion, data);
    auto it = m_copies.find(w);
    // Between frames KWin draws windows into small previews: those stay sharp.
    if (it == m_copies.end() || m_level <= 0.0 || !m_view || !effects->isOpenGLCompositing()) {
        return drawn;
    }
    const auto found = (*it)->find(m_view);
    if (found == (*it)->end()) {
        return drawn;
    }
    Copy &copy = found->second;
    const QRectF box = w->frameGeometry();
    if (copy.prepared) {
        if (!remake(copy, renderTarget, viewport, box)) {
            return drawn;
        }
    } else if (!copy.stale && !sameColour(copy.colour, renderTarget.colorDescription())) {
        // The screen's brightness or colours changed, and the copy has the old
        // ones. Only a frame that draws the whole wallpaper can make it again:
        // ask for one, and use the old copy until then.
        copy.stale = true;
        w->addRepaintFull();
    }
    if (!copy.texture[0]) {
        return drawn;
    }

    if (!m_drawShader) {
        m_drawShader = ShaderManager::instance()->generateCustomShader(ShaderTrait::MapTexture, QByteArray(s_drawVertex), QByteArray(s_drawFragment));
        if (!m_drawShader) {
            return drawn;
        }
    }

    // Exactly the pixels this frame repaints, worked out in screen pixels.
    // Going through logical sizes rounds outwards, and the windows above
    // only redraw inside the repaint, so those extra edge pixels were left
    // showing as thin lines.
    const double scale = viewport.scale();
    const QPointF origin = viewport.renderRect().topLeft();
    const QRectF boxDevice((box.left() - origin.x()) * scale, (box.top() - origin.y()) * scale, box.width() * scale, box.height() * scale);
    const Region area = deviceRegion.intersected(Region(Rect(boxDevice.toAlignedRect())));
    m_vertices.clear();
    for (const Rect &r : area.rects()) {
        const QRectF d = QRect(r);
        // Position for the projection; place on the wallpaper for the copy.
        const QRectF p = d.translated(origin * scale);
        const QPointF a = d.topLeft() / scale + origin - box.topLeft();
        const QPointF b = d.bottomRight() / scale + origin - box.topLeft();
        const GLVertex2D tl{QVector2D(p.left(), p.top()), QVector2D(a.x(), a.y())};
        const GLVertex2D tr{QVector2D(p.right(), p.top()), QVector2D(b.x(), a.y())};
        const GLVertex2D bl{QVector2D(p.left(), p.bottom()), QVector2D(a.x(), b.y())};
        const GLVertex2D br{QVector2D(p.right(), p.bottom()), QVector2D(b.x(), b.y())};
        m_vertices.insert(m_vertices.end(), {tl, tr, bl, tr, br, bl});
    }
    if (m_vertices.empty()) {
        return drawn;
    }

    GLTexture *texture = copy.texture[0].get();
    const QSize size = texture->size();
    // Wallpaper point (logical, from its top left) -> place in the copy.
    QMatrix4x4 localToUv = texture->matrix(NormalizedCoordinates);
    localToUv.scale(float(1.0 / box.width()), float(1.0 / box.height()));

    GLVertexBuffer *vbo = GLVertexBuffer::streamingBuffer();
    vbo->reset();
    vbo->setVertices(m_vertices);

    ShaderBinder binder(m_drawShader.get());
    GLShader *shader = binder.shader();
    shader->setUniform(GLShader::Mat4Uniform::ModelViewProjectionMatrix, viewport.projectionMatrix());
    shader->setUniform("localToUv", localToUv);
    shader->setUniform("texel", QVector2D(0.5f / size.width(), 0.5f / size.height()));
    shader->setUniform("level", float(m_level * data.opacity()));
    shader->setUniform("sampler", 0);

    glEnable(GL_BLEND);
    glBlendFunc(GL_ONE, GL_ONE_MINUS_SRC_ALPHA);
    texture->bind();
    vbo->render(GL_TRIANGLES);
    texture->unbind();
    glDisable(GL_BLEND);
    return drawn;
}

} // namespace KWin
