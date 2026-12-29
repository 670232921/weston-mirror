/* SPDX-License-Identifier: MIT
 * Import Wayland image offers into X11. WSLg exposes Windows CF_DIB as BMP.
 * Only read on a selection request. Keep conversion off the compositor thread.
 */
#include "config.h"
#include "xwayland.h"
#include <png.h>
#include <pthread.h>
#include <poll.h>
#include <sys/eventfd.h>
#include <errno.h>
#include <unistd.h>
#include <fcntl.h>
#include <stdlib.h>
#include <string.h>

#define MAX_BYTES (128u * 1024 * 1024)
#define BLOCK (64u * 1024)
#define TIMEOUT_MS 15000

struct clipboard_image {
	struct weston_wm *wm;
	xcb_selection_request_event_t req;
	struct wl_event_source *ready, *timer;
	int input, done, stop;
	pthread_t thread;
	bool running, convert, incr, restore;
	uint32_t prev_mask;
	uint8_t *data;
	size_t size, pos;
};

static uint32_t
le32(const uint8_t *p)
{
	return p[0] | ((uint32_t)p[1] << 8) | ((uint32_t)p[2] << 16) |
		((uint32_t)p[3] << 24);
}

/* Windows screenshots: packed 24-bit BGR or 32-bit BGRX, either row order.
 * The reserved byte of BI_RGB is not an alpha channel. */
static bool
bmp_to_png(struct clipboard_image *im)
{
	const uint8_t *b = im->data;
	if (im->size < 54 || b[0] != 'B' || b[1] != 'M')
		return false;
	uint32_t offset = le32(b + 10), header = le32(b + 14);
	uint32_t w = le32(b + 18), height = le32(b + 22);
	bool top = !!(height & 0x80000000u);
	uint32_t h = top ? 0u - height : height;
	uint32_t encoding = le32(b + 30);
	if (header < 40 || offset > im->size || offset < 54 ||
	    header > offset - 14 || !w || !h || w > 32768 || h > 32768 ||
	    b[26] != 1 || b[27] || b[29] || (b[28] != 24 && b[28] != 32))
		return false;
	if (encoding && !(encoding == 3 && b[28] == 32 && offset >= 66 &&
	    le32(b+54) == 0xff0000 && le32(b+58) == 0x00ff00 && le32(b+62) == 0xff))
		return false;
	size_t step = b[28] / 8, stride = (w * step + 3u) & ~(size_t)3;
	if (h > (im->size - offset) / stride || h > (MAX_BYTES / 4) / w)
		return false;
	uint8_t *rgb = malloc((size_t)w * h * 3);
	if (!rgb)
		return false;
	uint8_t *out = rgb;
	for (uint32_t row = 0; row < h; ++row) {
		const uint8_t *p = b + offset + stride * (top ? row : h - 1 - row);
		for (uint32_t x = 0; x < w; ++x, p += step) {
			*out++ = p[2];
			*out++ = p[1];
			*out++ = p[0];
		}
	}
	free(im->data);
	im->data = NULL;
	png_image img = { .version = PNG_IMAGE_VERSION, .width = w,
		.height = h, .format = PNG_FORMAT_RGB, .flags = PNG_IMAGE_FLAG_FAST };
	png_alloc_size_t size = PNG_IMAGE_PNG_SIZE_MAX(img);
	if (size && size <= MAX_BYTES)
		im->data = malloc(size);
	bool ok = im->data && png_image_write_to_memory(&img, im->data, &size,
							0, rgb, 0, NULL);
	png_image_free(&img);
	free(rgb);
	im->size = ok ? size : 0;
	return ok;
}

static void *
read_image(void *arg)
{
	struct clipboard_image *im = arg;
	struct pollfd p[2] = {{im->input, POLLIN, 0}, {im->stop, POLLIN, 0}};
	size_t cap = 0;
	bool ok = false;
	for (;;) {
		int n = poll(p, 2, TIMEOUT_MS);
		if (n < 0 && errno == EINTR)
			continue;
		if (n <= 0 || p[1].revents || (p[0].revents & (POLLERR | POLLNVAL)))
			break;
		if (im->size == cap) {
			if (cap == MAX_BYTES)
				break;
			cap = cap ? cap * 2 : BLOCK;
			void *tmp = realloc(im->data, cap);
			if (!tmp)
				break;
			im->data = tmp;
		}
		ssize_t len = read(im->input, im->data + im->size, cap - im->size);
		if (len < 0 && (errno == EINTR || errno == EAGAIN))
			continue;
		if (len <= 0) {
			ok = len == 0 && im->size && (!im->convert || bmp_to_png(im));
			break;
		}
		im->size += len;
	}
	if (!ok)
		im->size = 0;
	while (eventfd_write(im->done, 1) < 0 && errno == EINTR) {}
	return NULL;
}

static void
notify(xcb_connection_t *conn, const xcb_selection_request_event_t *r, bool ok)
{
	union { xcb_selection_notify_event_t event; char wire[32]; } msg = {0};
	msg.event.response_type = XCB_SELECTION_NOTIFY;
	msg.event.time = r->time;
	msg.event.requestor = r->requestor;
	msg.event.selection = r->selection;
	msg.event.target = r->target;
	msg.event.property = ok ? r->property : XCB_NONE;
	xcb_send_event(conn, 0, r->requestor, XCB_EVENT_MASK_NO_EVENT, msg.wire);
	xcb_flush(conn);
}

void
clipboard_image_cancel(struct weston_wm *wm)
{
	struct clipboard_image *im = wm->image;
	if (!im)
		return;
	wm->image = NULL;
	if (im->ready)
		wl_event_source_remove(im->ready);
	if (im->timer)
		wl_event_source_remove(im->timer);
	if (im->running) {
		while (eventfd_write(im->stop, 1) < 0 && errno == EINTR) {}
		pthread_join(im->thread, NULL);
	}
	if (im->restore) {
		xcb_change_window_attributes(wm->conn, im->req.requestor,
					     XCB_CW_EVENT_MASK, &im->prev_mask);
		xcb_flush(wm->conn);
	}
	if (im->input >= 0) close(im->input);
	if (im->done >= 0) close(im->done);
	if (im->stop >= 0) close(im->stop);
	free(im->data);
	free(im);
}

static int
expired(void *data)
{
	struct clipboard_image *im = data;
	if (!im->incr)
		notify(im->wm->conn, &im->req, false);
	clipboard_image_cancel(im->wm);
	return 0;
}

static int
ready(int fd, uint32_t mask, void *data)
{
	struct clipboard_image *im = data;
	struct weston_wm *wm = im->wm;
	xcb_selection_request_event_t *r = &im->req;
	pthread_join(im->thread, NULL);
	im->running = false;
	wl_event_source_remove(im->ready);
	im->ready = NULL;
	close(im->input);
	im->input = -1;
	if (!im->size)
		return expired(im);
	if (im->size <= BLOCK) {
		xcb_change_property(wm->conn, XCB_PROP_MODE_REPLACE, r->requestor,
				    r->property, r->target, 8, im->size, im->data);
		notify(wm->conn, r, true);
		clipboard_image_cancel(wm);
		return 0;
	}
	/* ICCCM INCR handshake. Some Chromium requestors are unmapped windows. */
	xcb_get_window_attributes_reply_t *a = xcb_get_window_attributes_reply(
		wm->conn, xcb_get_window_attributes(wm->conn, r->requestor), NULL);
	if (!a)
		return expired(im);
	im->prev_mask = a->your_event_mask;
	free(a);
	if (!(im->prev_mask & XCB_EVENT_MASK_PROPERTY_CHANGE)) {
		uint32_t flags = im->prev_mask | XCB_EVENT_MASK_PROPERTY_CHANGE;
		xcb_change_window_attributes(wm->conn, r->requestor, XCB_CW_EVENT_MASK, &flags);
		im->restore = true;
	}
	uint32_t size = im->size;
	im->incr = true;
	xcb_change_property(wm->conn, XCB_PROP_MODE_REPLACE, r->requestor,
			    r->property, wm->atom.incr, 32, 1, &size);
	notify(wm->conn, r, true);
	wl_event_source_timer_update(im->timer, TIMEOUT_MS);
	return 0;
}

bool
clipboard_image_property(struct weston_wm *wm, xcb_property_notify_event_t *ev)
{
	struct clipboard_image *im = wm->image;
	if (!im || !im->incr || ev->state != XCB_PROPERTY_DELETE ||
	    ev->window != im->req.requestor || ev->atom != im->req.property)
		return false;
	size_t n = im->size - im->pos;
	if (n > BLOCK)
		n = BLOCK;
	xcb_change_property(wm->conn, XCB_PROP_MODE_REPLACE, ev->window,
			    ev->atom, im->req.target, 8, n, im->data + im->pos);
	xcb_flush(wm->conn);
	im->pos += n;
	if (n)
		wl_event_source_timer_update(im->timer, TIMEOUT_MS);
	else
		clipboard_image_cancel(wm);
	return true;
}

bool
clipboard_image_request(struct weston_wm *wm, xcb_selection_request_event_t *request)
{
	xcb_selection_request_event_t r = *request;
	if (r.selection != wm->atom.clipboard)
		return false;
	if (!r.property)
		r.property = r.target;
	struct weston_seat *seat = weston_wm_pick_seat(wm);
	struct weston_data_source *src = seat ? seat->selection_data_source : NULL;
	bool bmp = false, png = false, text = false;
	char **mime;
	if (src) {
		wl_array_for_each(mime, &src->mime_types) {
			bmp |= !strcmp(*mime, "image/bmp");
			png |= !strcmp(*mime, "image/png");
			text |= !strcmp(*mime, "text/plain;charset=utf-8");
		}
	}
	if (r.target == wm->atom.targets && (bmp || png)) {
		xcb_atom_t types[6] = { wm->atom.timestamp, wm->atom.targets };
		unsigned n = 2;
		if (text) {
			types[n++] = wm->atom.utf8_string;
			types[n++] = wm->atom.text;
		}
		types[n++] = wm->atom.image_png;
		if (bmp)
			types[n++] = wm->atom.image_bmp;
		xcb_change_property(wm->conn, XCB_PROP_MODE_REPLACE, r.requestor,
				    r.property, XCB_ATOM_ATOM, 32, n, types);
		notify(wm->conn, &r, true);
		return true;
	}
	if (r.target != wm->atom.image_png && r.target != wm->atom.image_bmp) {
		if ((r.target == wm->atom.utf8_string || r.target == wm->atom.text) &&
		    (bmp || png) && !text) {
			notify(wm->conn, &r, false);
			return true;
		}
		return false;
	}
	bool native_png = png && r.target == wm->atom.image_png;
	int pipefd[2];
	if ((!native_png && !bmp) || !src || wm->image ||
	    pipe2(pipefd, O_CLOEXEC | O_NONBLOCK) < 0) {
		notify(wm->conn, &r, false);
		return true;
	}
	struct clipboard_image *im = calloc(1, sizeof *im);
	if (!im) {
		close(pipefd[0]);
		close(pipefd[1]);
		notify(wm->conn, &r, false);
		return true;
	}
	wm->image = im;
	im->wm = wm;
	im->req = r;
	im->input = pipefd[0];
	im->convert = !native_png && r.target == wm->atom.image_png;
	im->done = eventfd(0, EFD_CLOEXEC | EFD_NONBLOCK);
	im->stop = eventfd(0, EFD_CLOEXEC | EFD_NONBLOCK);
	im->timer = wl_event_loop_add_timer(wm->server->loop, expired, im);
	if (im->done >= 0)
		im->ready = wl_event_loop_add_fd(wm->server->loop, im->done,
						 WL_EVENT_READABLE, ready, im);
	if (!im->ready || im->stop < 0 || !im->timer ||
	    wl_event_source_timer_update(im->timer, TIMEOUT_MS) < 0 ||
	    pthread_create(&im->thread, NULL, read_image, im)) {
		close(pipefd[1]);
		expired(im);
		return true;
	}
	im->running = true;
	src->send(src, native_png ? "image/png" : "image/bmp", pipefd[1]);
	return true;
}

