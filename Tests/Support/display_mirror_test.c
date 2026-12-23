/* Exercise the real layout planner with fake display IDs. No CoreGraphics writes. */
#include <CoreGraphics/CoreGraphics.h>
#include <assert.h>
#include <string.h>

enum { laptop = 1, projector, dock, ipad, otherDock };
static uint32_t displays[] = {laptop, projector, dock, ipad, otherDock};
static uint32_t mirrors[6], detached[6], moved[6];
static int offset;

static CGError list(uint32_t capacity, CGDirectDisplayID *ids, uint32_t *count) {
    assert(capacity >= 5);
    memcpy(ids, displays, sizeof(displays));
    *count = 5;
    return kCGErrorSuccess;
}

#define CGGetOnlineDisplayList list
#define CGDisplayIsBuiltin(id) ((id) == laptop)
#define CGDisplayVendorNumber(id) ((id) == ipad ? 0x6161706c : ((id) == dock || (id) == otherDock ? 0x4d56 : 0))
#define CGDisplaySerialNumber(id) ((id) == dock ? 0x4d560001 : ((id) == otherDock ? 0x4d560002 : 0))
#define CGDisplayMirrorsDisplay(id) mirrors[id]
#define CGDisplayIsInMirrorSet(id) (mirrors[id] || mirrors[projector] == (id) || mirrors[ipad] == (id))
#define CGDisplayCopyDisplayMode(id) NULL
#define CGDisplayBounds(id) CGRectMake((id) * 100 + offset, 0, 100, 100)
#define CGConfigureDisplayOrigin(config, id, x, y) (++moved[id])
#define CGConfigureDisplayMirrorOfDisplay(config, id, master) (++detached[id])
#define CGConfigureDisplayWithDisplayMode(config, id, mode, options) abort()
#include "../../Sources/OizysCore/display.c"

int oizys_config_keep_modes(void) { return 1; }
uint32_t oizys_ddc_native_display_id(void) { return 0; }

int main(void) {
    mirrors[projector] = dock;
    assert(!head_needs_unmirror(dock));
    detach_mirror_set(NULL, dock);
    assert(!detached[projector]);

    /* An accidental virtual mirror still needs repair, even in a mixed group. */
    mirrors[ipad] = dock;
    mirrors[otherDock] = dock;
    assert(head_needs_unmirror(dock));
    detach_mirror_set(NULL, dock);
    assert(detached[ipad] && detached[otherDock] && !detached[projector]);
    mirrors[ipad] = mirrors[otherDock] = 0;
    mirrors[dock] = laptop;
    detach_mirror_set(NULL, dock);
    assert(detached[dock] && !detached[laptop]);

    /* A new native mirror pair must keep its negotiated origin and mode, including
       the source display whose own CGDisplayMirrorsDisplay returns zero. */
    memset(mirrors, 0, sizeof(mirrors));
    oizys_displays_snapshot();
    mirrors[projector] = laptop;
    offset = 20;
    plan_restore(NULL);
    assert(!moved[laptop] && !moved[projector]);
    assert(moved[ipad]); /* Unrelated layout recovery still works. */
    mirrors[projector] = 0;
    plan_restore(NULL);
    assert(moved[laptop] && moved[projector]);
    return 0;
}
