// WynlandOS - Zerp 2.0: pictures of the screen for clients
// (zwlr_screencopy_manager_v1, wlr-protocols, version 3).
//
// What screenshot and recording tools use on wlroots-like compositors:
// grim (a screenshot), wf-recorder (a video), xdg-desktop-portal-wlr (the
// portal's Screenshot and ScreenCast -- browsers' screen sharing, OBS).
//
// A client asks for a frame of the output (or a part of it); Zerp says the
// buffer it wants (shm, XRGB8888, the screen's size) and fills the
// client's buffer with what is on the screen: a grab of the scene, as
// `hyprctl dispatch zsnap` takes one. copy: at once; copy_with_damage (a
// recorder's): after Zerp's next frame -- the recording goes at the
// screen's own rate, and nothing is grabbed while nothing is drawn.
// No dmabuf: the pixels go through the CPU.
#pragma once

#include <QtCore/QObject>
#include <QtCore/QList>
#include <QtCore/QRect>

#include "qwayland-server-wlr-screencopy-unstable-v1.h"

class QQuickWindow;
class QWaylandCompositor;
class ZScreencopy;

class ZCopyFrame : public QtWaylandServer::zwlr_screencopy_frame_v1
{
public:
    ZCopyFrame(ZScreencopy *mgr, wl_client *client, uint32_t id, int version, QRect region);
    ~ZCopyFrame() override;
    void fill(const class QImage &screen);    // the pixels in, ready (or failed)
    bool waiting() const { return m_buffer && !m_done; }
    bool damaged() const { return m_damage; }

protected:
    void zwlr_screencopy_frame_v1_copy(Resource *resource, struct ::wl_resource *buffer) override;
    void zwlr_screencopy_frame_v1_copy_with_damage(Resource *resource, struct ::wl_resource *buffer) override;
    void zwlr_screencopy_frame_v1_destroy(Resource *resource) override;
    void zwlr_screencopy_frame_v1_destroy_resource(Resource *resource) override;

private:
    void copy(Resource *resource, struct ::wl_resource *buffer, bool damage);
    static void bufferGone(struct wl_listener *l, void *data);
    ZScreencopy *m_mgr;
    QRect m_region;                  // in the screen's pixels
    struct ::wl_resource *m_buffer = nullptr;
    struct Gone { struct wl_listener l; ZCopyFrame *f; } m_gone;
    bool m_damage = false, m_done = false;
};

class ZScreencopy : public QObject, public QtWaylandServer::zwlr_screencopy_manager_v1
{
public:
    ZScreencopy(QWaylandCompositor *compositor, QQuickWindow *window);
    QQuickWindow *window() const { return m_window; }
    void want(ZCopyFrame *f);        // to be filled: at once, or after the next frame
    void forget(ZCopyFrame *f) { m_pending.removeAll(f); }

protected:
    void zwlr_screencopy_manager_v1_capture_output(Resource *resource, uint32_t frame, int32_t overlay_cursor, struct ::wl_resource *output) override;
    void zwlr_screencopy_manager_v1_capture_output_region(Resource *resource, uint32_t frame, int32_t overlay_cursor, struct ::wl_resource *output,
                                                          int32_t x, int32_t y, int32_t width, int32_t height) override;
    void zwlr_screencopy_manager_v1_destroy(Resource *resource) override;

private:
    void make(Resource *resource, uint32_t frame, QRect logical);
    void flush(bool afterFrame);
    QQuickWindow *m_window;
    QList<ZCopyFrame *> m_pending;
    bool m_flushQueued = false;
};
