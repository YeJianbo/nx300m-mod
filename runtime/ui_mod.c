/* NX300M 1.15: wrap Ecore's real key callbacks, leaving stock UI rendering intact.
 * Ecore_Event_Key starts with keyname, verified in UI_Event_Convert at 0x1a4070.
 * No executable patches or camera hardware accesses are performed here.
 */
extern void *dlsym(void *, const char *);
extern int fprintf(void *, const char *, ...);
extern int strcmp(const char *, const char *);
extern int setvbuf(void *, char *, int, unsigned int);
extern void *fopen(const char *, const char *);
extern int fscanf(void *, const char *, ...);
extern int fclose(void *);
extern int remove(const char *);
extern void *stdout, *stderr;
#include "pw_control.h"
typedef int (*KeyCallback)(void *, int, void *);
typedef struct { const char *keyname; } KeyEvent;
typedef struct { KeyCallback callback; void *data; void *handler; } KeySlot;
static KeySlot slots[16];
static int key_down, key_up;
static void *event_add_symbol, *event_del_symbol;
static void *event_down_symbol, *event_up_symbol;
static void *ui_symbol(void **slot, void *handle, const char *name) {
    void *value = __atomic_load_n(slot, __ATOMIC_ACQUIRE);
    if (!value) {
        value = dlsym(handle, name);
        if (value) __atomic_store_n(slot, value, __ATOMIC_RELEASE);
    }
    return value;
}

static int dial_locked(void) {
    int value = 0;
    void *file = fopen("/var/run/nx300m-dial-lock", "r");
    if (file) { if (fscanf(file, "%d", &value) != 1) value = 0; fclose(file); }
    return value == 1;
}
/* REC-remap live quality apply (K01): mfw-rec-key.sh writes a fresh
 * nonce to this file after a verified APPPREF_QUALITY change. Consume
 * it exactly once here, on the UI thread before the stock handler runs,
 * by calling the stock UI_Load_Image_Quality_Value (exported in the
 * 1.15 dynsym), which re-reads the preference and re-applies the
 * capture format. Without this hook the change still lands at the next
 * stock reload point; with it, the very next key already sees it. */
static char rec_quality_seen[32];
static void (*rec_quality_reload)(void);
static int rec_quality_tried;
static void rec_quality_consume(void) {
    char nonce[32] = {0};
    void *file = fopen("/var/run/nx300m-rec-quality-request", "r");
    if (!file) return;
    int got = fscanf(file, "%31[0-9]", nonce);
    fclose(file);
    if (got != 1 || !nonce[0] || (nonce[0] == '0' && !nonce[1])) return;
    if (!strcmp(nonce, rec_quality_seen)) return;
    unsigned int i;
    for (i = 0; i < sizeof rec_quality_seen - 1 && nonce[i]; i++)
        rec_quality_seen[i] = nonce[i];
    rec_quality_seen[i] = 0;
    remove("/var/run/nx300m-rec-quality-request");
    if (!rec_quality_tried) {
        rec_quality_tried = 1;
        rec_quality_reload = (void (*)(void))dlsym((void *)0, "_Z27UI_Load_Image_Quality_Valuev");
        if (!rec_quality_reload)
            rec_quality_reload = (void (*)(void))dlsym((void *)-1, "_Z27UI_Load_Image_Quality_Valuev");
    }
    if (rec_quality_reload) {
        fprintf(stderr, "[NX MOD] rec quality reload nonce=%s\n", nonce);
        rec_quality_reload();
    } else {
        fprintf(stderr, "[NX MOD] rec quality reload unavailable nonce=%s\n", nonce);
    }
}
static int key_bridge(void *data, int type, void *event) {
    KeySlot *slot = data;
    const char *name = event ? ((KeyEvent *)event)->keyname : 0;
    rec_quality_consume();
    int scroll = name && (!strcmp(name, "XF86ScrollUp") || !strcmp(name, "XF86ScrollDown"));
    int blocked = scroll && dial_locked();
    if (blocked) {
        fprintf(stderr, "[NX MOD] key name=%s blocked=1\n", name);
        return 0;
    }
    return slot->callback(slot->data, type, event);
}
void *ecore_event_handler_add(int type, KeyCallback callback, void *data) {
    void *(*original)(int, KeyCallback, void *) = (void *(*)(int, KeyCallback, void *))
        ui_symbol(&event_add_symbol, (void *)-1, "ecore_event_handler_add");
    if (!key_down) {
        int *down = (int *)ui_symbol(&event_down_symbol, (void *)0, "ECORE_EVENT_KEY_DOWN");
        int *up = (int *)ui_symbol(&event_up_symbol, (void *)0, "ECORE_EVENT_KEY_UP");
        if (down) key_down = *down;
        if (up) key_up = *up;
    }
    if (type > 0 && (type == key_down || type == key_up)) {
        for (unsigned int i = 0; i < 16; i++) if (!slots[i].handler) {
            slots[i].callback = callback; slots[i].data = data;
            slots[i].handler = original(type, key_bridge, &slots[i]);
            return slots[i].handler;
        }
    }
    return original(type, callback, data);
}
void *ecore_event_handler_del(void *handler) {
    void *(*original)(void *) = (void *(*)(void *))
        ui_symbol(&event_del_symbol, (void *)-1, "ecore_event_handler_del");
    void *result = original(handler);
    for (unsigned int i = 0; i < 16; i++) if (slots[i].handler == handler) {
        result = slots[i].data; slots[i].handler = 0; break;
    }
    return result;
}
__attribute__((constructor)) static void initialize(void) {
    /* Stock stdout is otherwise block buffered, hiding the last UI transition. */
    setvbuf(stdout, (char *)0, 2, 0);
    fprintf(stderr, "[NX MOD] stock key bridge loaded; dial lock defaults off\n");
}
