/* SPDX-License-Identifier: MIT
 * Export X11 image/png offers through the RDP backend's image/bmp path.
 * A separate requestor keeps image INCR transfers independent of text.
 */
#include "config.h"
#include "xwayland.h"
#include <errno.h>
#include <fcntl.h>
#include <png.h>
#include <pthread.h>
#include <stdlib.h>
#include <string.h>
#include <sys/eventfd.h>
#include <unistd.h>

#define MAX_IMAGE_BYTES (128u * 1024 * 1024)
#define EXPORT_TIMEOUT_MS 15000
#define BMP_HEADER 54u

struct image_export {
	struct weston_wm *wm;
	xcb_window_t window;
	struct wl_event_source *watch, *timer;
	int output, done;
	bool incremental, running;
	pthread_t thread;
	uint8_t *png, *bmp;
	size_t length, capacity, size, written;
};

static void
put_le32(uint8_t *p, uint32_t n)
{
	p[0] = n;
	p[1] = n >> 8;
	p[2] = n >> 16;
	p[3] = n >> 24;
}

/* The RDP backend strips the 14-byte BMP file header to obtain CF_DIB.
 * Emit padded, bottom-up BGR rows and flatten transparency onto white. */
static void *
decode_png(void *arg)
{
	struct image_export *im = arg;
	png_image img = { .version = PNG_IMAGE_VERSION };
	png_color white = { 255, 255, 255 };
	size_t stride, pixels;
	uint8_t *bmp;

	if (!png_image_begin_read_from_memory(&img, im->png, im->length))
		goto out;
	if (!img.width || !img.height || img.width > 32768 || img.height > 32768)
		goto out;
	stride = (img.width * 3u + 3u) & ~(size_t)3;
	if (img.height > (MAX_IMAGE_BYTES - BMP_HEADER) / stride)
		goto out;
	pixels = stride * img.height;
	bmp = calloc(1, BMP_HEADER + pixels);
	if (!bmp)
		goto out;
	img.format = PNG_FORMAT_BGR;
	if (!png_image_finish_read(&img, &white, bmp + BMP_HEADER,
				   -(png_int_32)stride, NULL)) {
		free(bmp);
		goto out;
	}
	bmp[0] = 'B';
	bmp[1] = 'M';
	put_le32(bmp + 2, BMP_HEADER + pixels);
	put_le32(bmp + 10, BMP_HEADER);
	put_le32(bmp + 14, 40);
	put_le32(bmp + 18, img.width);
	put_le32(bmp + 22, img.height);
	bmp[26] = 1;
	bmp[28] = 24;
	put_le32(bmp + 34, pixels);
	im->bmp = bmp;
	im->size = BMP_HEADER + pixels;
out:
	png_image_free(&img);
	while (eventfd_write(im->done, 1) < 0 && errno == EINTR) {}
	return NULL;
}

void
clipboard_export_cancel(struct weston_wm *wm)
{
	struct image_export *im = wm->image_export;
	if (!im)
		return;
	wm->image_export = NULL;
	if (im->timer)
		wl_event_source_remove(im->timer);
	if (im->watch)
		wl_event_source_remove(im->watch);
	if (im->running)
		pthread_join(im->thread, NULL);
	if (im->window) {
		xcb_destroy_window(wm->conn, im->window);
		xcb_flush(wm->conn);
	}
	if (im->done >= 0)
		close(im->done);
	close(im->output);
	free(im->png);
	free(im->bmp);
	free(im);
}

static int
expire_export(void *arg)
{
	clipboard_export_cancel(arg);
	return 0;
}

static int
write_bmp(int fd, uint32_t mask, void *arg)
{
	struct image_export *im = arg;
	if (mask & WL_EVENT_WRITABLE) {
		ssize_t n = write(fd, im->bmp + im->written, im->size - im->written);
		if (n < 0 && (errno == EINTR || errno == EAGAIN))
			return 0;
		if (n > 0) {
			im->written += n;
			if (im->written < im->size)
				return 0;
		}
	}
	clipboard_export_cancel(im->wm);
	return 0;
}

static int
decoded(int fd, uint32_t mask, void *arg)
{
	struct image_export *im = arg;
	pthread_join(im->thread, NULL);
	im->running = false;
	wl_event_source_remove(im->watch);
	im->watch = NULL;
	free(im->png);
	im->png = NULL;
	if (im->bmp)
		im->watch = wl_event_loop_add_fd(im->wm->server->loop, im->output,
						   WL_EVENT_WRITABLE, write_bmp, im);
	if (!im->watch)
		clipboard_export_cancel(im->wm);
	return 0;
}

static bool
read_export(struct image_export *im)
{
	struct weston_wm *wm = im->wm;
	xcb_get_property_cookie_t cookie;
	xcb_get_property_reply_t *reply;
	bool ok = false;
	size_t n;

	/* Deleting the property acknowledges each INCR chunk, including the
	 * initial size hint. Never allocate based on the owner's size hint. */
	cookie = xcb_get_property(wm->conn, 1, im->window, wm->atom.wl_selection,
				  XCB_GET_PROPERTY_TYPE_ANY, 0,
				  (MAX_IMAGE_BYTES - im->length) / 4 + 1);
	reply = xcb_get_property_reply(wm->conn, cookie, NULL);
	if (!reply)
		return false;
	if (reply->bytes_after)
		goto out;
	if (!im->incremental && reply->type == wm->atom.incr) {
		/* Some X11 owners omit the INCR size hint entirely. */
		ok = reply->format == 32 && reply->value_len <= 1;
		im->incremental = ok;
		goto out;
	}
	if (reply->type != wm->atom.image_png || reply->format != 8)
		goto out;
	n = reply->value_len;
	if (n > MAX_IMAGE_BYTES - im->length)
		goto out;
	if (n) {
		if (im->length + n > im->capacity) {
			size_t cap = im->capacity ? im->capacity : 65536;
			while (cap < im->length + n)
				cap *= 2;
			uint8_t *tmp = realloc(im->png, cap);
			if (!tmp)
				goto out;
			im->png = tmp;
			im->capacity = cap;
		}
		memcpy(im->png + im->length, xcb_get_property_value(reply), n);
		im->length += n;
		if (im->incremental) {
			ok = true;
			goto out;
		}
	}
	if (!im->length)
		goto out;
	im->done = eventfd(0, EFD_CLOEXEC | EFD_NONBLOCK);
	if (im->done < 0)
		goto out;
	im->watch = wl_event_loop_add_fd(wm->server->loop, im->done,
					  WL_EVENT_READABLE, decoded, im);
	if (!im->watch || pthread_create(&im->thread, NULL, decode_png, im))
		goto out;
	im->running = true;
	ok = true;
out:
	free(reply);
	return ok;
}

bool
clipboard_export_event(struct weston_wm *wm, xcb_generic_event_t *event)
{
	struct image_export *im = wm->image_export;
	if (!im)
		return false;
	if (EVENT_TYPE(event) == XCB_SELECTION_NOTIFY) {
		xcb_selection_notify_event_t *e = (void *)event;
		if (e->requestor != im->window)
			return false;
		if (im->watch || im->incremental)
			return true;
		if (e->selection != wm->atom.clipboard || e->target != wm->atom.image_png ||
		    e->property != wm->atom.wl_selection || !read_export(im))
			clipboard_export_cancel(wm);
		return true;
	}
	if (EVENT_TYPE(event) == XCB_PROPERTY_NOTIFY) {
		xcb_property_notify_event_t *e = (void *)event;
		if (e->window != im->window)
			return false;
		if (e->atom == wm->atom.wl_selection && e->state == XCB_PROPERTY_NEW_VALUE &&
		    im->incremental && !im->watch && !read_export(im))
			clipboard_export_cancel(wm);
		return true;
	}
	return false;
}

void
clipboard_export_png(struct weston_wm *wm, int fd)
{
	struct image_export *im;
	uint32_t flags = XCB_EVENT_MASK_PROPERTY_CHANGE;
	int status = fcntl(fd, F_GETFL);

	if (wm->image_export || status < 0 ||
	    fcntl(fd, F_SETFL, status | O_NONBLOCK) < 0) {
		close(fd);
		return;
	}
	im = calloc(1, sizeof *im);
	if (!im) {
		close(fd);
		return;
	}
	im->wm = wm;
	wm->image_export = im;
	im->output = fd;
	im->done = -1;
	im->timer = wl_event_loop_add_timer(wm->server->loop, expire_export, wm);
	if (!im->timer || wl_event_source_timer_update(im->timer, EXPORT_TIMEOUT_MS) < 0) {
		clipboard_export_cancel(wm);
		return;
	}
	im->window = xcb_generate_id(wm->conn);
	xcb_create_window(wm->conn, 0, im->window, wm->screen->root, 0, 0, 1, 1, 0,
			  XCB_WINDOW_CLASS_INPUT_ONLY, XCB_COPY_FROM_PARENT,
			  XCB_CW_EVENT_MASK, &flags);
	xcb_convert_selection(wm->conn, im->window, wm->atom.clipboard,
			      wm->atom.image_png, wm->atom.wl_selection, XCB_CURRENT_TIME);
	xcb_flush(wm->conn);
}
