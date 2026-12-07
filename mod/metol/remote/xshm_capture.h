/* Client-side MIT-SHM image readback for the disposable X11 capture worker.
 *
 * The camera sysroot has no XShm.h; these declarations match the stock
 * libXext.so.6 ABI already used by mod/metol/nxui_ximage.h. The helper keeps
 * one attached segment for the worker's lifetime and returns NULL on an
 * unsupported extension, segment/attach failure, or an XShmGetImage error so
 * the caller can use its original XGetImage path. */
#ifndef NX_REMOTE_XSHM_CAPTURE_H
#define NX_REMOTE_XSHM_CAPTURE_H
#include <X11/Xlib.h>
#include <string.h>
#include <sys/ipc.h>
#include <sys/shm.h>

typedef unsigned long XShmSeg;
typedef struct {
    XShmSeg shmseg;
    int shmid;
    char *shmaddr;
    Bool readOnly;
} XShmSegmentInfo;
extern Bool XShmQueryExtension(Display *);
extern XImage *XShmCreateImage(Display *, Visual *, unsigned int, int, char *,
                               XShmSegmentInfo *, unsigned int, unsigned int);
extern Bool XShmAttach(Display *, XShmSegmentInfo *);
extern Bool XShmDetach(Display *, XShmSegmentInfo *);
extern Bool XShmGetImage(Display *, Drawable, XImage *, int, int, unsigned long);

struct nx_xshm_capture {
    Display *display;
    int checked, available, failed;
    int width, height, attached;
    int owns_segment; /* 已 shmget 且尚未成功 IPC_RMID 的段；零初始化为 0 */
    XShmSegmentInfo info;
    XImage *image;
};

static int nx_xshm_error;
static int nx_xshm_error_handler(Display *display, XErrorEvent *event) {
    (void)display; (void)event;
    nx_xshm_error = 1;
    return 0;
}

static void nx_xshm_release(struct nx_xshm_capture *state) {
    if (state->attached && state->display) {
        XShmDetach(state->display, &state->info);
        XSync(state->display, False);
        state->attached = 0;
    }
    if (state->image) {
        /* XDestroyImage frees image->data; shmaddr is owned by shmdt(). */
        state->image->data = NULL;
        XDestroyImage(state->image);
        state->image = NULL;
    }
    if (state->info.shmaddr && state->info.shmaddr != (char *)-1) {
        shmdt(state->info.shmaddr);
        state->info.shmaddr = NULL;
    }
    /* 只删除本进程创建且尚未成功标记的段；失败时保留 ID，下一次释放重试。 */
    if (state->owns_segment && state->info.shmid >= 0) {
        if (shmctl(state->info.shmid, IPC_RMID, NULL) == 0) {
            state->info.shmid = -1;
            state->owns_segment = 0;
        }
    }
    state->width = state->height = 0;
}

static int nx_xshm_create(Display *display, int width, int height,
                          struct nx_xshm_capture *state) {
    int screen = DefaultScreen(display);
    XShmSegmentInfo *info = &state->info;
    /* 上一次释放未能 IPC_RMID 的段仍由本进程持有；先让 release 重试，
     * 不能 memset 丢掉段 ID。 */
    if (state->owns_segment && info->shmid >= 0) return 0;
    memset(info, 0, sizeof *info);
    info->shmid = -1;
    info->shmaddr = (char *)-1;
    state->display = display;
    state->image = XShmCreateImage(display, DefaultVisual(display, screen),
                                   (unsigned int)DefaultDepth(display, screen),
                                   ZPixmap, NULL, info,
                                   (unsigned int)width, (unsigned int)height);
    if (!state->image) return 0;
    size_t bytes = (size_t)state->image->bytes_per_line * (size_t)height;
    if (!bytes) return 0;
    info->shmid = shmget(IPC_PRIVATE, bytes, IPC_CREAT | 0600);
    if (info->shmid < 0) return 0;
    state->owns_segment = 1;
    info->shmaddr = shmat(info->shmid, NULL, 0);
    if (info->shmaddr == (char *)-1) {
        info->shmaddr = NULL;
        return 0;
    }
    state->image->data = info->shmaddr;
    info->readOnly = False;
    XErrorHandler old = XSetErrorHandler(nx_xshm_error_handler);
    nx_xshm_error = 0;
    Bool attached = XShmAttach(display, info);
    XSync(display, False);
    XSetErrorHandler(old);
    if (!attached || nx_xshm_error) return 0;
    state->attached = 1;
    /* The server now owns a reference; after a successful IPC_RMID the
     * segment disappears on detach or process exit instead of leaking after
     * every worker restart. If IPC_RMID fails, keep shmid/ownership so
     * nx_xshm_release() can retry instead of losing the handle. */
    if (shmctl(info->shmid, IPC_RMID, NULL) == 0) {
        info->shmid = -1;
        state->owns_segment = 0;
    }
    return 1;
}

/* Return the cached shared XImage, or NULL after disabling this state. The
 * caller must not destroy the returned image; nx_xshm_release() does that. */
static XImage *nx_xshm_get_image(Display *display, Drawable drawable,
                                 int width, int height,
                                 struct nx_xshm_capture *state) {
    if (!state->checked) {
        state->available = XShmQueryExtension(display) ? 1 : 0;
        state->checked = 1;
    }
    if (!state->available || state->failed) return NULL;
    if (state->width != width || state->height != height) {
        nx_xshm_release(state);
        if (state->owns_segment) {
            state->failed = 1;
            return NULL;
        }
        state->width = width;
        state->height = height;
        state->info.shmid = -1;
        state->info.shmaddr = (char *)-1;
    }
    if (!state->image && !nx_xshm_create(display, width, height, state)) {
        state->failed = 1;
        nx_xshm_release(state);
        return NULL;
    }
    XErrorHandler old = XSetErrorHandler(nx_xshm_error_handler);
    nx_xshm_error = 0;
    Bool ok = XShmGetImage(display, drawable, state->image, 0, 0, AllPlanes);
    XSync(display, False);
    XSetErrorHandler(old);
    if (!ok || nx_xshm_error) {
        state->failed = 1;
        nx_xshm_release(state);
        return NULL;
    }
    return state->image;
}
#endif
