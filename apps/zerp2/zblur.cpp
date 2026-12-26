// WynlandOS - Zerp's blur (zblur.h).
//
// The picture is taken from the framebuffer in the middle of the frame, at
// the tile's place in the drawing order: everything under the window is
// there, nothing over it. (A render node that says nothing of depth makes Qt
// draw strictly back to front.) Half size at once, two to four times halved
// and back: about 1/3 of the screen's pixels in all for a full-screen window.
#include "zblur.h"
#include <QtGui/QOpenGLContext>
#include <QtGui/QOpenGLExtraFunctions>
#include <QtQuick/QSGRenderNode>
#include <algorithm>
#include <cmath>
#include <cstdio>

static constexpr int kLevels = 5;     // 1/2, 1/4, 1/8, 1/16, 1/32: strength + 2 of them used
static constexpr int kReach[] = { 48, 80, 160 };   // how far the blur looks, in the screen's pixels
static constexpr int kGrid = 32;      // the picture starts on this grid: no shimmer as a window moves

struct ZBlurPicture
{
    GLuint tex[kLevels] = {}, fbo[kLevels] = {};
    int capW = 0, capH = 0;           // level 0 as allocated (grown in steps)
    int useW = 0, useH = 0;           // and as used now
    int x0 = 0, y0 = 0;               // its corner in the framebuffer
    bool ready = false;

    void release()
    {
        ready = false;
        capW = capH = 0;
        if (QOpenGLContext *c = QOpenGLContext::currentContext(); c && tex[0]) {
            c->extraFunctions()->glDeleteFramebuffers(kLevels, fbo);
            c->extraFunctions()->glDeleteTextures(kLevels, tex);
        }
        std::fill_n(tex, kLevels, 0);
        std::fill_n(fbo, kLevels, 0);
    }
};

namespace {

using GL = QOpenGLExtraFunctions;

// what Qt's renderer had set, put back at the end
struct Saved
{
    GL *gl;
    GLint prog, vao, activeTex, tex, sampler, drawFbo, readFbo, vp[4], sc[4], bsRGB, bdRGB, bsA, bdA, beRGB, beA;
    GLboolean mask[4], depthMask;
    GLboolean on[5];
    static constexpr GLenum caps[5] = { GL_BLEND, GL_SCISSOR_TEST, GL_DEPTH_TEST, GL_STENCIL_TEST, GL_CULL_FACE };

    explicit Saved(GL *g) : gl(g)
    {
        gl->glGetIntegerv(GL_CURRENT_PROGRAM, &prog);
        gl->glGetIntegerv(GL_VERTEX_ARRAY_BINDING, &vao);
        gl->glGetIntegerv(GL_ACTIVE_TEXTURE, &activeTex);
        gl->glActiveTexture(GL_TEXTURE0);
        gl->glGetIntegerv(GL_TEXTURE_BINDING_2D, &tex);
        gl->glGetIntegerv(GL_SAMPLER_BINDING, &sampler);
        gl->glGetIntegerv(GL_DRAW_FRAMEBUFFER_BINDING, &drawFbo);
        gl->glGetIntegerv(GL_READ_FRAMEBUFFER_BINDING, &readFbo);
        gl->glGetIntegerv(GL_VIEWPORT, vp);
        gl->glGetIntegerv(GL_SCISSOR_BOX, sc);
        gl->glGetIntegerv(GL_BLEND_SRC_RGB, &bsRGB);
        gl->glGetIntegerv(GL_BLEND_DST_RGB, &bdRGB);
        gl->glGetIntegerv(GL_BLEND_SRC_ALPHA, &bsA);
        gl->glGetIntegerv(GL_BLEND_DST_ALPHA, &bdA);
        gl->glGetIntegerv(GL_BLEND_EQUATION_RGB, &beRGB);
        gl->glGetIntegerv(GL_BLEND_EQUATION_ALPHA, &beA);
        gl->glGetBooleanv(GL_COLOR_WRITEMASK, mask);
        gl->glGetBooleanv(GL_DEPTH_WRITEMASK, &depthMask);
        for (int i = 0; i < 5; i++) on[i] = gl->glIsEnabled(caps[i]);
        gl->glBindSampler(0, 0);
        gl->glColorMask(GL_TRUE, GL_TRUE, GL_TRUE, GL_TRUE);
        gl->glDepthMask(GL_FALSE);
        gl->glDisable(GL_DEPTH_TEST);
        gl->glDisable(GL_CULL_FACE);
    }
    ~Saved()
    {
        gl->glBindFramebuffer(GL_DRAW_FRAMEBUFFER, GLuint(drawFbo));
        gl->glBindFramebuffer(GL_READ_FRAMEBUFFER, GLuint(readFbo));
        gl->glViewport(vp[0], vp[1], vp[2], vp[3]);
        gl->glScissor(sc[0], sc[1], sc[2], sc[3]);
        gl->glBlendFuncSeparate(GLenum(bsRGB), GLenum(bdRGB), GLenum(bsA), GLenum(bdA));
        gl->glBlendEquationSeparate(GLenum(beRGB), GLenum(beA));
        gl->glColorMask(mask[0], mask[1], mask[2], mask[3]);
        gl->glDepthMask(depthMask);
        for (int i = 0; i < 5; i++) on[i] ? gl->glEnable(caps[i]) : gl->glDisable(caps[i]);
        gl->glBindTexture(GL_TEXTURE_2D, GLuint(tex));
        gl->glBindSampler(0, GLuint(sampler));
        gl->glActiveTexture(GLenum(activeTex));
        gl->glBindVertexArray(GLuint(vao));
        gl->glUseProgram(GLuint(prog));
    }
};

const char *kPassVert = R"(
out vec2 v;
void main() {
    vec2 p = vec2(float((gl_VertexID << 1) & 2), float(gl_VertexID & 2));
    v = p;
    gl_Position = vec4(p * 2.0 - 1.0, 0.0, 1.0);
}
)";
// v over the part of the source in use; top: the last texel's middle of it
const char *kDownFrag = R"(
in vec2 v;
out vec4 c;
uniform sampler2D t;
uniform vec2 use, top, px;
vec3 at(vec2 u) { return texture(t, clamp(u, px * 0.5, top)).rgb; }
void main() {
    vec2 u = v * use, d = px * 1.2;
    vec3 s = at(u) * 4.0;
    s += at(u - d) + at(u + d) + at(u + vec2(d.x, -d.y)) + at(u + vec2(-d.x, d.y));
    c = vec4(s / 8.0, 1.0);
}
)";
const char *kUpFrag = R"(
in vec2 v;
out vec4 c;
uniform sampler2D t;
uniform vec2 use, top, px;
vec3 at(vec2 u) { return texture(t, clamp(u, px * 0.5, top)).rgb; }
void main() {
    vec2 u = v * use, h = px * 0.6;
    vec3 s = at(u + vec2(-2.0 * h.x, 0.0)) + at(u + vec2(2.0 * h.x, 0.0))
           + at(u + vec2(0.0, 2.0 * h.y)) + at(u + vec2(0.0, -2.0 * h.y));
    s += 2.0 * (at(u + h) + at(u - h) + at(u + vec2(h.x, -h.y)) + at(u + vec2(-h.x, h.y)));
    c = vec4(s / 12.0, 1.0);
}
)";
const char *kFrostVert = R"(
uniform mat4 m;
uniform vec2 size;
out vec2 p;
void main() {
    p = vec2(float(gl_VertexID & 1), float(gl_VertexID >> 1)) * size;
    gl_Position = m * vec4(p, 0.0, 1.0);
}
)";
const char *kFrostFrag = R"(
in vec2 p;
out vec4 c;
uniform sampler2D t;
uniform vec2 size, from, px, top;
uniform float radius, alpha;
void main() {
    vec3 k = texture(t, clamp((gl_FragCoord.xy - from) * 0.5 * px, px * 0.5, top)).rgb;
    k = mix(vec3(dot(k, vec3(0.2126, 0.7152, 0.0722))), k, 1.2);          // a little more colour
    k += (fract(52.9829189 * fract(dot(gl_FragCoord.xy, vec2(0.06711056, 0.00583715)))) - 0.5) / 128.0;  // no bands
    vec2 q = abs(p - size * 0.5) - size * 0.5 + radius;
    float d = length(max(q, 0.0)) + min(max(q.x, q.y), 0.0) - radius;
    float a = alpha * clamp(0.5 - d / max(fwidth(d), 0.0001), 0.0, 1.0);
    c = vec4(clamp(k, 0.0, 1.0) * a, a);
}
)";

struct Programs
{
    GLuint down = 0, up = 0, frost = 0, vao = 0;
    bool ok = false;

    static GLuint build(GL *gl, const QByteArray &head, const char *vs, const char *fs)
    {
        const GLuint p = gl->glCreateProgram();
        for (int i = 0; i < 2; i++) {
            const QByteArray src = head + (i ? fs : vs);
            const char *s = src.constData();
            const GLuint sh = gl->glCreateShader(i ? GL_FRAGMENT_SHADER : GL_VERTEX_SHADER);
            gl->glShaderSource(sh, 1, &s, nullptr);
            gl->glCompileShader(sh);
            GLint good = 0;
            gl->glGetShaderiv(sh, GL_COMPILE_STATUS, &good);
            if (!good) {
                char log[600] = "";
                gl->glGetShaderInfoLog(sh, sizeof log, nullptr, log);
                fprintf(stderr, "[zerp2] blur: a shader does not compile: %s\n", log);
            }
            gl->glAttachShader(p, sh);
            gl->glDeleteShader(sh);
        }
        gl->glLinkProgram(p);
        GLint good = 0;
        gl->glGetProgramiv(p, GL_LINK_STATUS, &good);
        if (good) return p;
        gl->glDeleteProgram(p);
        return 0;
    }
    explicit Programs(QOpenGLContext *c)
    {
        GL *gl = c->extraFunctions();
        const QSurfaceFormat f = c->format();
        if (f.majorVersion() < 3) {
            fprintf(stderr, "[zerp2] blur: OpenGL %d.%d is too old, none\n", f.majorVersion(), f.minorVersion());
            return;
        }
        const QByteArray head = c->isOpenGLES() ? "#version 300 es\nprecision highp float;\n"
                              : f.profile() == QSurfaceFormat::CoreProfile ? "#version 150\n" : "#version 130\n";
        down = build(gl, head, kPassVert, kDownFrag);
        up = build(gl, head, kPassVert, kUpFrag);
        frost = build(gl, head, kFrostVert, kFrostFrag);
        gl->glGenVertexArrays(1, &vao);
        ok = down && up && frost;
        fprintf(stderr, "[zerp2] blur: %s (OpenGL%s %d.%d)\n", ok ? "ready" : "FAILED",
                c->isOpenGLES() ? " ES" : "", f.majorVersion(), f.minorVersion());
    }
};
// one GL context for Zerp's life
Programs *programs()
{
    QOpenGLContext *c = QOpenGLContext::currentContext();
    static QOpenGLContext *whose = nullptr;
    static Programs *p = nullptr;
    if (!c) return nullptr;
    if (!p || whose != c) { p = new Programs(c); whose = c; }
    return p->ok ? p : nullptr;
}

class BackdropNode : public QSGRenderNode
{
public:
    std::shared_ptr<ZBlurPicture> pic;
    QSizeF size;
    int strength = 2;

    ~BackdropNode() override { releaseResources(); }
    void releaseResources() override { if (pic) pic->release(); }
    QRectF rect() const override { return QRectF(QPointF(0, 0), size); }
    RenderingFlags flags() const override { return BoundedRectRendering; }
    StateFlags changedStates() const override
    {
        return DepthState | StencilState | ScissorState | ColorState | BlendState | CullState | ViewportState | RenderTargetState;
    }

    void render(const RenderState *state) override
    {
        pic->ready = false;
        Programs *pr = programs();
        if (!pr || size.isEmpty()) return;
        GL *gl = QOpenGLContext::currentContext()->extraFunctions();
        Saved was(gl);

        // where the tile is in the framebuffer, and the blur's reach around it
        const QMatrix4x4 m = *state->projectionMatrix() * *matrix();
        float l = 1e9f, r = -1e9f, b = 1e9f, t = -1e9f;
        for (int i = 0; i < 4; i++) {
            const QVector3D p = m.map(QVector3D(i & 1 ? float(size.width()) : 0.f, i & 2 ? float(size.height()) : 0.f, 0.f));
            const float x = was.vp[0] + (p.x() * .5f + .5f) * was.vp[2], y = was.vp[1] + (p.y() * .5f + .5f) * was.vp[3];
            l = std::min(l, x); r = std::max(r, x); b = std::min(b, y); t = std::max(t, y);
        }
        const float right = float(was.vp[0] + was.vp[2]), above = float(was.vp[1] + was.vp[3]);
        if (!(r > was.vp[0] && l < right && t > was.vp[1] && b < above)) return;       // not on the screen
        const int reach = kReach[strength - 1], levels = strength + 2;
        const int x0 = std::max(was.vp[0], int(std::floor((l - reach) / kGrid)) * kGrid);
        const int y0 = std::max(was.vp[1], int(std::floor((b - reach) / kGrid)) * kGrid);
        const int x1 = int(std::min(right, std::ceil((r + reach) / kGrid) * kGrid));
        const int y1 = int(std::min(above, std::ceil((t + reach) / kGrid) * kGrid));
        pic->x0 = x0; pic->y0 = y0;
        pic->useW = std::max(1, (x1 - x0) / 2); pic->useH = std::max(1, (y1 - y0) / 2);
        if (!room(gl)) return;

        // half size, by the GPU's own scaling
        gl->glDisable(GL_SCISSOR_TEST);
        gl->glDisable(GL_STENCIL_TEST);
        gl->glDisable(GL_BLEND);
        gl->glBindFramebuffer(GL_READ_FRAMEBUFFER, GLuint(was.drawFbo));
        gl->glBindFramebuffer(GL_DRAW_FRAMEBUFFER, pic->fbo[0]);
        gl->glBlitFramebuffer(x0, y0, x0 + pic->useW * 2, y0 + pic->useH * 2, 0, 0, pic->useW, pic->useH,
                              GL_COLOR_BUFFER_BIT, GL_LINEAR);
        gl->glBindVertexArray(pr->vao);
        gl->glUseProgram(pr->down);
        for (int i = 1; i < levels; i++) pass(gl, pr->down, i - 1, i);
        gl->glUseProgram(pr->up);
        for (int i = levels - 1; i > 0; i--) pass(gl, pr->up, i, i - 1);
        pic->ready = true;
    }

private:
    static int part(int n, int level) { return std::max(1, (n + (1 << level) - 1) >> level); }

    void pass(GL *gl, GLuint prog, int from, int to)
    {
        const float cw = float(part(pic->capW, from)), ch = float(part(pic->capH, from));
        const float uw = float(part(pic->useW, from)), uh = float(part(pic->useH, from));
        gl->glBindFramebuffer(GL_DRAW_FRAMEBUFFER, pic->fbo[to]);
        gl->glViewport(0, 0, part(pic->useW, to), part(pic->useH, to));
        gl->glBindTexture(GL_TEXTURE_2D, pic->tex[from]);
        gl->glUniform2f(gl->glGetUniformLocation(prog, "use"), uw / cw, uh / ch);
        gl->glUniform2f(gl->glGetUniformLocation(prog, "top"), (uw - .5f) / cw, (uh - .5f) / ch);
        gl->glUniform2f(gl->glGetUniformLocation(prog, "px"), 1.f / cw, 1.f / ch);
        gl->glDrawArrays(GL_TRIANGLES, 0, 3);
    }

    // textures big enough: grown in steps, given back when far too big (a
    // window on its way to another size would make new ones a frame)
    bool room(GL *gl)
    {
        const int w = (pic->useW + 255) & ~255, h = (pic->useH + 255) & ~255;
        if (pic->tex[0] && w <= pic->capW && h <= pic->capH && pic->capW * pic->capH <= 4 * w * h) return true;
        const int cw = std::max(w, pic->tex[0] && pic->capW <= 2 * w ? pic->capW : 0);
        const int ch = std::max(h, pic->tex[0] && pic->capH <= 2 * h ? pic->capH : 0);
        pic->release();
        pic->capW = cw; pic->capH = ch;
        gl->glGenTextures(kLevels, pic->tex);
        gl->glGenFramebuffers(kLevels, pic->fbo);
        for (int i = 0; i < kLevels; i++) {
            gl->glBindTexture(GL_TEXTURE_2D, pic->tex[i]);
            gl->glTexImage2D(GL_TEXTURE_2D, 0, GL_RGBA8, part(cw, i), part(ch, i), 0, GL_RGBA, GL_UNSIGNED_BYTE, nullptr);
            gl->glTexParameteri(GL_TEXTURE_2D, GL_TEXTURE_MIN_FILTER, GL_LINEAR);
            gl->glTexParameteri(GL_TEXTURE_2D, GL_TEXTURE_MAG_FILTER, GL_LINEAR);
            gl->glTexParameteri(GL_TEXTURE_2D, GL_TEXTURE_WRAP_S, GL_CLAMP_TO_EDGE);
            gl->glTexParameteri(GL_TEXTURE_2D, GL_TEXTURE_WRAP_T, GL_CLAMP_TO_EDGE);
            gl->glBindFramebuffer(GL_DRAW_FRAMEBUFFER, pic->fbo[i]);
            gl->glFramebufferTexture2D(GL_DRAW_FRAMEBUFFER, GL_COLOR_ATTACHMENT0, GL_TEXTURE_2D, pic->tex[i], 0);
            if (gl->glCheckFramebufferStatus(GL_DRAW_FRAMEBUFFER) != GL_FRAMEBUFFER_COMPLETE) {
                fprintf(stderr, "[zerp2] blur: no %dx%d target\n", part(cw, i), part(ch, i));
                pic->release();
                return false;
            }
        }
        return true;
    }
};

class FrostNode : public QSGRenderNode
{
public:
    std::shared_ptr<ZBlurPicture> pic;
    QSizeF size;
    float radius = 0;

    QRectF rect() const override { return QRectF(QPointF(0, 0), size); }
    RenderingFlags flags() const override { return BoundedRectRendering; }
    StateFlags changedStates() const override { return DepthState | ColorState | BlendState | CullState; }

    void render(const RenderState *state) override
    {
        Programs *pr = programs();
        if (!pr || !pic || !pic->ready || size.isEmpty()) return;
        GL *gl = QOpenGLContext::currentContext()->extraFunctions();
        Saved was(gl);
        const QMatrix4x4 m = *state->projectionMatrix() * *matrix();
        const float px = 1.f / float(pic->capW), py = 1.f / float(pic->capH);
        const GLuint p = pr->frost;
        gl->glEnable(GL_BLEND);
        gl->glBlendEquation(GL_FUNC_ADD);
        gl->glBlendFunc(GL_ONE, GL_ONE_MINUS_SRC_ALPHA);
        gl->glBindVertexArray(pr->vao);
        gl->glUseProgram(p);
        gl->glBindTexture(GL_TEXTURE_2D, pic->tex[0]);
        gl->glUniformMatrix4fv(gl->glGetUniformLocation(p, "m"), 1, GL_FALSE, m.constData());
        gl->glUniform2f(gl->glGetUniformLocation(p, "size"), float(size.width()), float(size.height()));
        gl->glUniform2f(gl->glGetUniformLocation(p, "from"), float(pic->x0), float(pic->y0));
        gl->glUniform2f(gl->glGetUniformLocation(p, "px"), px, py);
        gl->glUniform2f(gl->glGetUniformLocation(p, "top"), (float(pic->useW) - .5f) * px, (float(pic->useH) - .5f) * py);
        gl->glUniform1f(gl->glGetUniformLocation(p, "radius"), radius);
        gl->glUniform1f(gl->glGetUniformLocation(p, "alpha"), float(inheritedOpacity()));
        gl->glDrawArrays(GL_TRIANGLE_STRIP, 0, 4);
    }
};

} // namespace

ZBackdrop::ZBackdrop() : m_picture(std::make_shared<ZBlurPicture>()) 
{
    setFlag(ItemHasContents, true);
    connect(this, &ZBackdrop::changed, this, &QQuickItem::update);
}

QSGNode *ZBackdrop::updatePaintNode(QSGNode *old, UpdatePaintNodeData *)
{
    auto *n = static_cast<BackdropNode *>(old);
    if (!n) n = new BackdropNode;
    n->pic = m_picture;
    n->size = size();
    n->strength = std::clamp(m_strength, 1, 3);
    n->markDirty(QSGNode::DirtyMaterial);
    return n;
}

ZFrost::ZFrost()
{
    setFlag(ItemHasContents, true);
    connect(this, &ZFrost::changed, this, &QQuickItem::update);
}

QSGNode *ZFrost::updatePaintNode(QSGNode *old, UpdatePaintNodeData *)
{
    auto *n = static_cast<FrostNode *>(old);
    if (!n) n = new FrostNode;
    n->pic = m_source ? m_source->picture() : nullptr;
    n->size = size();
    n->radius = float(m_radius);
    n->markDirty(QSGNode::DirtyMaterial);
    return n;
}
