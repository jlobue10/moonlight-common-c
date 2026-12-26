// A controller state queued after a controller touch event must be sent after it.
//
// Controller states with unchanged buttons are merged into the state packet that is
// already waiting in the queue. A touch event queued in between did not end that
// batch, so a later state was merged into the packet AHEAD of the touch: the host
// saw the newer sticks and triggers with the older pad position and the pad update
// right behind it. Drive the real producers and the real sender and read the order
// the packets leave in.
#include "../src/Limelight-internal.h"
static int hookSend(unsigned char*, int, uint8_t, uint32_t, bool);
#define sendInputPacketOnControlStream hookSend
#include "../src/InputStream.c"
#undef sendInputPacketOnControlStream
#include <stdio.h>

// One sent packet: 'S' controller state, 'T' controller touch, 'M' controller motion.
typedef struct {
    char kind;
    int controller;
    int value; // 'S': left stick X, 'T': touch event type, 'M': motion type
} SENT_PACKET;
static SENT_PACKET sent[16];
static int sends, checks, failures;

static int hookSend(unsigned char* data, int length, uint8_t channel, uint32_t flags, bool more) {
    NV_INPUT_HEADER header;
    (void)channel; (void)flags; (void)more;
    if (sends >= 16 || length < (int)sizeof(header)) {
        return 0;
    }
    memcpy(&header, data, sizeof(header));
    if (header.magic == LE32(SS_CONTROLLER_TOUCH_MAGIC) && length == sizeof(SS_CONTROLLER_TOUCH_PACKET)) {
        SS_CONTROLLER_TOUCH_PACKET touch;
        memcpy(&touch, data, sizeof(touch));
        sent[sends++] = (SENT_PACKET){'T', touch.controllerNumber, touch.eventType};
    }
    else if (header.magic == LE32(SS_CONTROLLER_MOTION_MAGIC) && length == sizeof(SS_CONTROLLER_MOTION_PACKET)) {
        SS_CONTROLLER_MOTION_PACKET motion;
        memcpy(&motion, data, sizeof(motion));
        sent[sends++] = (SENT_PACKET){'M', motion.controllerNumber, motion.motionType};
    }
    else if (length == sizeof(NV_MULTI_CONTROLLER_PACKET)) {
        NV_MULTI_CONTROLLER_PACKET state;
        memcpy(&state, data, sizeof(state));
        sent[sends++] = (SENT_PACKET){'S', LE16(state.controllerNumber), LE16(state.leftStickX)};
    }
    return 0;
}
static void check(bool ok, const char* message) {
    ++checks;
    failures += !ok;
    printf("%s %s\n", ok ? "PASS" : "FAIL", message);
}
// Buttons and triggers never change in this test, so nothing but a touch ends a batch.
static void state(uint8_t controller, short axis) {
    if (LiSendMultiControllerEvent(controller, 3, 0, 0, 0, axis, 0, 0, 0) != 0) {
        check(false, "controller state accepted");
    }
}
static void touch(uint8_t controller, uint8_t eventType) {
    if (LiSendControllerTouchEvent2(controller, eventType, 1, 0, 0.5f, 0.5f, 1.0f) != 0) {
        check(false, "controller touch accepted");
    }
}
static void drain(void) {
    sends = 0;
    memset(sent, 0, sizeof(sent));
    LbqSignalQueueDrain(&packetQueue);
    inputSendThreadProc(NULL);
    LbqDestroyLinkedBlockingQueue(&packetQueue);
    LbqInitializeLinkedBlockingQueue(&packetQueue, MAX_QUEUED_INPUT_PACKETS);
}
static bool is(int i, char kind, int controller, int value) {
    return i < sends && sent[i].kind == kind && sent[i].controller == controller && sent[i].value == value;
}
static void printSent(void) {
    printf("     (sent:");
    for (int i = 0; i < sends; i++) printf(" %c%d=%d", sent[i].kind, sent[i].controller, sent[i].value);
    printf(")\n");
}

int main(void) {
    memcpy(AppVersionQuad, (int[]){7, 1, 431, -1}, sizeof(AppVersionQuad));
    SunshineFeatureFlags = LI_FF_CONTROLLER_TOUCH_EVENTS;
    if (initializeInputStream() != 0) return 2;
    initialized = true;

    // Without a touch in between, states with unchanged buttons still merge.
    state(0, 10);
    state(0, 20);
    drain();
    check(sends == 1 && is(0, 'S', 0, 20), "two states without a touch between them still merge into one");
    printSent();

    // S1, T, S2: S2 must not be merged into S1, which is ahead of T.
    state(0, 10);
    touch(0, LI_TOUCH_EVENT_MOVE);
    state(0, 20);
    drain();
    check(sends == 3 && is(0, 'S', 0, 10) && is(1, 'T', 0, LI_TOUCH_EVENT_MOVE) && is(2, 'S', 0, 20),
          "state, pad move, state leave in that order");
    printSent();

    // The same for the events that put a finger down and lift it.
    state(0, 10);
    touch(0, LI_TOUCH_EVENT_DOWN);
    state(0, 20);
    touch(0, LI_TOUCH_EVENT_UP);
    state(0, 30);
    drain();
    check(sends == 5 && is(0, 'S', 0, 10) && is(1, 'T', 0, LI_TOUCH_EVENT_DOWN) && is(2, 'S', 0, 20) &&
          is(3, 'T', 0, LI_TOUCH_EVENT_UP) && is(4, 'S', 0, 30),
          "a state queued after pad down or pad up stays behind it");
    printSent();

    // States queued after the touch merge with each other, behind the touch.
    state(0, 10);
    touch(0, LI_TOUCH_EVENT_MOVE);
    state(0, 20);
    state(0, 30);
    drain();
    check(sends == 3 && is(0, 'S', 0, 10) && is(1, 'T', 0, LI_TOUCH_EVENT_MOVE) && is(2, 'S', 0, 30),
          "states queued after the touch merge with each other behind it");
    printSent();

    // A touch ends the batch of its own controller only.
    state(0, 10);
    state(1, 11);
    PPACKET_HOLDER other = currentQueuedControllerPacket[1];
    touch(0, LI_TOUCH_EVENT_MOVE);
    check(currentQueuedControllerPacket[0] == NULL && other != NULL && currentQueuedControllerPacket[1] == other,
          "a touch ends the pending batch of its own controller and of no other");
    state(0, 20);
    state(1, 21);
    drain();
    check(sends == 4 && is(0, 'S', 0, 10) && is(1, 'S', 1, 21) && is(2, 'T', 0, LI_TOUCH_EVENT_MOVE) && is(3, 'S', 0, 20),
          "another controller's states still merge across the touch");
    printSent();

    // The batch slot is the controller number on the wire, which wraps at 16.
    state(2, 10);
    touch(18, LI_TOUCH_EVENT_MOVE);
    state(2, 20);
    drain();
    check(sends == 3 && is(0, 'S', 2, 10) && is(1, 'T', 2, LI_TOUCH_EVENT_MOVE) && is(2, 'S', 2, 20),
          "a touch for controller 18 is controller 2 on the wire and ends controller 2's batch");
    printSent();

    // The older entry point without a touchpad index goes the same way.
    state(0, 10);
    check(LiSendControllerTouchEvent(0, LI_TOUCH_EVENT_MOVE, 0, 0.5f, 0.5f, 1.0f) == 0, "LiSendControllerTouchEvent accepted");
    state(0, 20);
    drain();
    check(sends == 3 && is(0, 'S', 0, 10) && is(1, 'T', 0, LI_TOUCH_EVENT_MOVE) && is(2, 'S', 0, 20),
          "LiSendControllerTouchEvent keeps the order too");
    printSent();

    // A touch the queue rejects is not sent, so it leaves the batch alone.
    state(0, 10);
    PPACKET_HOLDER pending = currentQueuedControllerPacket[0];
    for (int i = 1; i < MAX_QUEUED_INPUT_PACKETS; i++) {
        LiSendControllerBatteryEvent(1, LI_BATTERY_STATE_FULL, 100);
    }
    check(LiSendControllerTouchEvent2(0, LI_TOUCH_EVENT_MOVE, 1, 0, 0.5f, 0.5f, 1.0f) == LBQ_BOUND_EXCEEDED &&
          pending != NULL && currentQueuedControllerPacket[0] == pending,
          "a touch rejected by a full queue leaves the pending batch in place");
    drain();

    // Motion is left out on purpose: it travels on its own ENet channel, so the host
    // gets no order between it and the controller state, and its packet carries the
    // newest sensor values at the time it is sent whatever its place in the queue.
    state(0, 10);
    check(LiSendControllerMotionEvent(0, LI_MOTION_TYPE_GYRO, 1.0f, 2.0f, 3.0f) == 0, "motion accepted");
    state(0, 20);
    drain();
    check(sends == 2 && is(0, 'S', 0, 20) && is(1, 'M', 0, LI_MOTION_TYPE_GYRO),
          "a motion event does not end the controller batch");
    printSent();

    initialized = false;
    LbqSignalQueueShutdown(&packetHolderFreeList);
    LbqSignalQueueShutdown(&packetQueue);
    destroyInputStream();
    printf("%d checks, %d failures\n", checks, failures);
    return failures != 0;
}
