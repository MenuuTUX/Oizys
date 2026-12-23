#include "../../Sources/OizysCore/usb_session.c"
static int writes;
static IOReturn status;
static IOReturn write_frame(void *self, UInt8 pipe, void *data, UInt32 size, UInt32 idle, UInt32 timeout) {
    writes++;
    return status;
}
/* Completes a queued write at once, or leaves it for AbortPipe to cancel. */
static UInt32 lost;
static int stuck;
static IOAsyncCallback1 callback;
static void *context;
static IOReturn queue_frame(void *self, UInt8 pipe, void *data, UInt32 size, UInt32 idle, UInt32 timeout,
                            IOAsyncCallback1 done, void *refcon) {
    writes++;
    callback = done; context = refcon;
    if (!stuck) done(refcon, status, (void *)(uintptr_t)(size - lost));
    return kIOReturnSuccess;
}
static IOReturn abort_pipe(void *self, UInt8 pipe) {
    callback(context, kIOReturnAborted, NULL);
    return kIOReturnSuccess;
}
static int test_queued_frames(OizysSession *s, const uint8_t *bytes) {
    int before = writes;
    status = 0;
    if (oizys_session_bulk_out_finish(s, 8) != 0) return 32;
    if (oizys_session_bulk_out_begin(s, 8, bytes, 2048) != 2048 || writes != before + 1 ||
        oizys_session_bulk_out_finish(s, 8) != 0) return 32;
    /* A failed or short write is reported once, by whichever call comes next. */
    status = kIOReturnNotResponding;
    if (oizys_session_bulk_out_begin(s, 8, bytes, 2048) != 2048 ||
        oizys_session_bulk_out_finish(s, 8) != -1 || oizys_session_bulk_out_finish(s, 8) != 0) return 32;
    status = 0; lost = 1;
    if (oizys_session_bulk_out_begin(s, 8, bytes, 2048) != 2048 ||
        oizys_session_bulk_out_begin(s, 8, bytes, 2048) != -1) return 32;
    lost = 0; before = writes;
    if (oizys_session_bulk_out_begin(s, 8, bytes, 2048) != 2048 ||
        oizys_session_bulk_out_frame(s, 8, bytes, 2048) != 2048 || writes != before + 2) return 32;
    /* A completion that never comes is cancelled and fails, rather than hanging the worker. */
    if (mach_port_allocate(mach_task_self(), MACH_PORT_RIGHT_RECEIVE, &s->completions)) return 32;
    stuck = 1;
    int failure = oizys_session_bulk_out_begin(s, 8, bytes, 2048) != 2048 ||
                  oizys_session_bulk_out_finish(s, 8) != -1;
    stuck = 0;
    mach_port_mod_refs(mach_task_self(), s->completions, MACH_PORT_RIGHT_RECEIVE, -1);
    return failure ? 32 : 0;
}
int test_usb_frames(void) {
    USBInterface interface = {0}; interface.WritePipeTO = write_frame;
    interface.WritePipeAsyncTO = queue_frame; interface.AbortPipe = abort_pipe;
    USBInterface *vtable = &interface;
    OizysSession s = {0}; s.iface = &vtable; s.pipes[0x08] = 1;
    uint8_t *bytes = calloc(1, 196608);
    if (!bytes) return 64;
    size_t sizes[] = {1040, 2048, 65536, 196608};
    int failure = 0;
    for (unsigned i = 0; i < 4; i++) {
        int before = writes;
        if (oizys_session_bulk_out_frame(&s, 8, bytes, sizes[i]) != (int)sizes[i] || writes != before + 1) failure |= 1;
    }
    status = kIOReturnUnderrun;
    if (oizys_session_bulk_out_frame(&s, 8, bytes, 2048) != -1) failure |= 2;
    status = kIOReturnNotResponding;
    if (oizys_session_bulk_out_frame(&s, 8, bytes, 2048) != -1) failure |= 4;
    int before = writes;
    if (oizys_session_bulk_out_frame(&s, 8, bytes, 0) != -1 ||
        oizys_session_bulk_out_frame(&s, 8, bytes, (size_t)INT_MAX + 1) != -1 ||
        oizys_session_bulk_out_frame(&s, 8, NULL, 32) != -1 || writes != before) failure |= 8;
    failure |= test_queued_frames(&s, bytes);
    status = 0;
    atomic_store(&s.closing, 1);
    if (oizys_session_bulk_out_frame(&s, 8, bytes, 32) != -1 ||
        oizys_session_bulk_out_begin(&s, 8, bytes, 32) != -1) failure |= 16;
    free(bytes);
    return failure;
}
