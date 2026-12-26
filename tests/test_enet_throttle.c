// ENet must not discard unreliable input packets before they are sent.
//
// Runs ENet's own throttle update (enet_peer_throttle, called for every acknowledged reliable
// packet) on a peer set up the way startControlStream leaves it, and reads the throttle with
// the rule ENet's sender applies to each unreliable packet.
#include "../src/ControlStream.c"

// The sender's rule (enet_protocol_check_outgoing_commands): a counter advances by
// ENET_PEER_PACKET_THROTTLE_COUNTER per unreliable packet, modulo the scale, and the packet is
// discarded while the counter is above the throttle.
static unsigned discardedOf(const ENetPeer* enetPeer, unsigned packets) {
    unsigned counter = 0, discarded = 0;
    for (unsigned i = 0; i < packets; i++) {
        counter = (counter + ENET_PEER_PACKET_THROTTLE_COUNTER) % ENET_PEER_PACKET_THROTTLE_SCALE;
        discarded += counter > enetPeer->packetThrottle;
    }
    return discarded;
}

// A connected peer with ENet's defaults (enet_peer_reset) whose last 5 second window measured
// a 30 ms round trip with a variance of 3 ms.
static void connectedPeer(ENetPeer* enetPeer) {
    memset(enetPeer, 0, sizeof(*enetPeer));
    enetPeer->packetThrottle = ENET_PEER_DEFAULT_PACKET_THROTTLE;
    enetPeer->packetThrottleLimit = ENET_PEER_PACKET_THROTTLE_SCALE;
    enetPeer->packetThrottleAcceleration = ENET_PEER_PACKET_THROTTLE_ACCELERATION;
    enetPeer->packetThrottleDeceleration = ENET_PEER_PACKET_THROTTLE_DECELERATION;
    enetPeer->packetThrottleInterval = ENET_PEER_PACKET_THROTTLE_INTERVAL;
    enetPeer->lastRoundTripTime = 30;
    enetPeer->lastRoundTripTimeVariance = 3;
}

static int check(bool ok, const char* name) {
    printf("%s %s\n", ok ? "PASS" : "FAIL", name);
    return ok ? 0 : 1;
}

int main(void) {
    int failures = 0;
    ENetPeer stock, ours;

    // The behaviour this guards against: four slow round trips and ENet discards packets.
    connectedPeer(&stock);
    failures += check(discardedOf(&stock, 3200) == 0, "ENet's defaults discard nothing while round trips are steady");
    for (int i = 0; i < 4; i++) enet_peer_throttle(&stock, 60);
    failures += check(stock.packetThrottle < stock.packetThrottleLimit && discardedOf(&stock, 3200) > 0,
                      "with ENet's defaults a few slow round trips make the sender discard unreliable packets");
    printf("     (throttle %u of %u: %u of 3200 packets discarded)\n",
           (unsigned)stock.packetThrottle, (unsigned)stock.packetThrottleLimit, discardedOf(&stock, 3200));

    // The control stream's peer: no round trip lowers the throttle.
    connectedPeer(&ours);
    keepUnreliableEnetPackets(&ours);
    for (int i = 0; i < 1000; i++) enet_peer_throttle(&ours, 30 + (i * 37) % 200);
    failures += check(ours.packetThrottle == ENET_PEER_PACKET_THROTTLE_SCALE && discardedOf(&ours, 3200) == 0,
                      "the control stream's peer keeps the throttle fully open through 1000 slow and fast round trips");

    // A peer that was already throttled when the setting is applied is opened again.
    connectedPeer(&ours);
    for (int i = 0; i < 6; i++) enet_peer_throttle(&ours, 90);
    bool lowered = ours.packetThrottle < ours.packetThrottleLimit;
    keepUnreliableEnetPackets(&ours);
    failures += check(lowered && ours.packetThrottle == ours.packetThrottleLimit && discardedOf(&ours, 3200) == 0,
                      "a throttle that was already lowered is opened when the setting is applied");

    // A limit below the scale (a bandwidth limit, which Moonlight and Sunshine do not set) is respected.
    connectedPeer(&ours);
    ours.packetThrottleLimit = 20;
    ours.packetThrottle = 14;
    keepUnreliableEnetPackets(&ours);
    bool atLimit = ours.packetThrottle == 20;
    for (int i = 0; i < 100; i++) enet_peer_throttle(&ours, i % 2 ? 10 : 90);
    failures += check(atLimit && ours.packetThrottle == 20, "a bandwidth limit on the throttle is neither exceeded nor lowered");

    return failures ? 1 : 0;
}
