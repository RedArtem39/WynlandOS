// WynlandOS - Zerp 2.0: pictures of the screen for clients (zscreencopy.h).
#include "zscreencopy.h"

#include <QtCore/QTimer>
#include <QtGui/QImage>
#include <QtQuick/QQuickWindow>
#include <QtWaylandCompositor/QWaylandCompositor>

#include <wayland-server-core.h>
#include <wayland-server-protocol.h>
#include <cstring>
#include <ctime>

// ---------------------------------------------------------------- a frame

ZCopyFrame::ZCopyFrame(ZScreencopy *mgr, wl_client *client, uint32_t id, int version, QRect region)
    : QtWaylandServer::zwlr_screencopy_frame_v1(client, int(id), version), m_mgr(mgr), m_region(region)
{
    m_gone.f = this;
    m_gone.l.notify = bufferGone;
    // the buffer it is to bring: shm, XRGB8888 (QImage's RGB32 byte for
    // byte), the region's size
    send_buffer(WL_SHM_FORMAT_XRGB8888, uint32_t(region.width()), uint32_t(region.height()), uint32_t(region.width() * 4));
    if (version >= 3) send_buffer_done();
}

ZCopyFrame::~ZCopyFrame()
{
    if (m_buffer) wl_list_remove(&m_gone.l.link);
}

void ZCopyFrame::bufferGone(struct wl_listener *l, void *)
{
    // (the listener is the first member of Gone)
    ZCopyFrame *f = reinterpret_cast<Gone *>(l)->f;
    wl_list_remove(&f->m_gone.l.link);
    f->m_buffer = nullptr;
    f->m_mgr->forget(f);
    if (!f->m_done) { f->m_done = true; f->send_failed(); }
}

void ZCopyFrame::copy(Resource *resource, struct ::wl_resource *buffer, bool damage)
{
    if (m_buffer || m_done) {
        wl_resource_post_error(resource->handle, error_already_used, "the frame was already copied");
        return;
    }
    struct ::wl_shm_buffer *shm = wl_shm_buffer_get(buffer);
    if (!shm) {
        wl_resource_post_error(resource->handle, error_invalid_buffer, "not an shm buffer (no dmabuf here)");
        return;
    }
    const uint32_t fmt = wl_shm_buffer_get_format(shm);
    if ((fmt != WL_SHM_FORMAT_XRGB8888 && fmt != WL_SHM_FORMAT_ARGB8888) ||
        wl_shm_buffer_get_width(shm) != m_region.width() || wl_shm_buffer_get_height(shm) != m_region.height() ||
        wl_shm_buffer_get_stride(shm) < m_region.width() * 4) {
        wl_resource_post_error(resource->handle, error_invalid_buffer, "the buffer is not the one asked for");
        return;
    }
    m_buffer = buffer;
    wl_resource_add_destroy_listener(buffer, &m_gone.l);
    m_damage = damage;
    m_mgr->want(this);
}

void ZCopyFrame::zwlr_screencopy_frame_v1_copy(Resource *resource, struct ::wl_resource *buffer) { copy(resource, buffer, false); }
void ZCopyFrame::zwlr_screencopy_frame_v1_copy_with_damage(Resource *resource, struct ::wl_resource *buffer) { copy(resource, buffer, true); }
void ZCopyFrame::zwlr_screencopy_frame_v1_destroy(Resource *resource) { wl_resource_destroy(resource->handle); }
void ZCopyFrame::zwlr_screencopy_frame_v1_destroy_resource(Resource *)
{
    m_mgr->forget(this);
    delete this;
}

void ZCopyFrame::fill(const QImage &screen)
{
    if (m_done || !m_buffer) return;
    struct ::wl_shm_buffer *shm = wl_shm_buffer_get(m_buffer);
    const QRect r = m_region.intersected(screen.rect());
    if (!shm || r.isEmpty()) { m_done = true; send_failed(); return; }
    const int stride = wl_shm_buffer_get_stride(shm);
    wl_shm_buffer_begin_access(shm);
    uchar *dst = static_cast<uchar *>(wl_shm_buffer_get_data(shm));
    // (the region may stick out of the screen: what is outside stays black)
    if (r != m_region) memset(dst, 0, size_t(stride) * size_t(m_region.height()));
    for (int y = r.top(); y <= r.bottom(); y++)
        memcpy(dst + size_t(y - m_region.top()) * size_t(stride) + size_t(r.left() - m_region.left()) * 4,
               screen.constScanLine(y) + size_t(r.left()) * 4, size_t(r.width()) * 4);
    wl_shm_buffer_end_access(shm);
    wl_list_remove(&m_gone.l.link);
    m_buffer = nullptr;
    m_done = true;
    send_flags(0);
    if (m_damage) send_damage(0, 0, uint32_t(m_region.width()), uint32_t(m_region.height()));
    timespec ts;
    clock_gettime(CLOCK_MONOTONIC, &ts);
    send_ready(uint32_t(uint64_t(ts.tv_sec) >> 32), uint32_t(ts.tv_sec & 0xFFFFFFFF), uint32_t(ts.tv_nsec));
}

// ---------------------------------------------------------------- the manager

ZScreencopy::ZScreencopy(QWaylandCompositor *compositor, QQuickWindow *window)
    : QtWaylandServer::zwlr_screencopy_manager_v1(compositor->display(), 3), m_window(window)
{
    // a frame drawn: what waited for one (a recorder's) is filled
    connect(window, &QQuickWindow::frameSwapped, this, [this] { if (!m_pending.isEmpty()) flush(true); }, Qt::QueuedConnection);
}

void ZScreencopy::make(Resource *resource, uint32_t frame, QRect logical)
{
    const qreal dpr = m_window->effectiveDevicePixelRatio();
    const QRect screen(0, 0, qRound(m_window->width() * dpr), qRound(m_window->height() * dpr));
    QRect r = logical.isNull() ? screen
            : QRect(qRound(logical.x() * dpr), qRound(logical.y() * dpr), qRound(logical.width() * dpr), qRound(logical.height() * dpr));
    if (r.width() <= 0 || r.height() <= 0) r = screen;
    new ZCopyFrame(this, resource->client(), frame, resource->version(), r);
}

void ZScreencopy::zwlr_screencopy_manager_v1_capture_output(Resource *resource, uint32_t frame, int32_t, struct ::wl_resource *)
{
    make(resource, frame, QRect());
}

void ZScreencopy::zwlr_screencopy_manager_v1_capture_output_region(Resource *resource, uint32_t frame, int32_t, struct ::wl_resource *,
                                                                   int32_t x, int32_t y, int32_t width, int32_t height)
{
    make(resource, frame, QRect(x, y, width, height));
}

void ZScreencopy::zwlr_screencopy_manager_v1_destroy(Resource *resource) { wl_resource_destroy(resource->handle); }

void ZScreencopy::want(ZCopyFrame *f)
{
    if (!m_pending.contains(f)) m_pending.append(f);
    if (!f->damaged()) {
        // a screenshot: now (one grab for all that wait)
        if (!m_flushQueued) { m_flushQueued = true; QTimer::singleShot(0, this, [this] { m_flushQueued = false; flush(false); }); }
    } else {
        // a recorder's: after the next frame -- and one is asked for, so a
        // still screen still gives its first picture
        QTimer::singleShot(50, this, [this] { if (!m_pending.isEmpty()) m_window->update(); });
    }
}

void ZScreencopy::flush(bool afterFrame)
{
    QList<ZCopyFrame *> now;
    for (ZCopyFrame *f : m_pending)
        if (f->waiting() && (afterFrame || !f->damaged())) now.append(f);
    if (now.isEmpty()) return;
    for (ZCopyFrame *f : now) m_pending.removeAll(f);
    // the scene as it is, the screen's pixels (as zsnap)
    // (alpha bytes ignored, as the XRGB plane does: an XRGB client drawn
    // unblended leaves 0s that a premultiplied conversion turns black)
    QImage g = m_window->grabWindow();
    if (g.format() == QImage::Format_RGBA8888_Premultiplied || g.format() == QImage::Format_RGBA8888)
        g.reinterpretAsFormat(QImage::Format_RGBX8888);
    else if (g.format() == QImage::Format_ARGB32_Premultiplied || g.format() == QImage::Format_ARGB32)
        g.reinterpretAsFormat(QImage::Format_RGB32);
    const QImage screen = g.convertToFormat(QImage::Format_RGB32);
    for (ZCopyFrame *f : now) f->fill(screen);
}
