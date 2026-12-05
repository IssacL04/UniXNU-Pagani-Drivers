// SPDX-License-Identifier: BSD-2-Clause-Patent
#pragma once
#include "PaganiMotionDevice.h"

// Owned by the QRTR provider. Run all methods on its serial worker, outside
// the router lock. Call stop before destroying the session or its transport.
// The provider supplies the work loop used by HID children.
class PaganiMotionSession {
public:
    struct Transport {
        uint64_t (*milliseconds)(IOService *);
        // Enqueue only if service 400 still has this generation.
        int (*send)(IOService *, uint32_t generation, unsigned conn, uint32_t node, uint32_t port,
                    const uint8_t *data, uint32_t length);
        // Schedules tick on the worker. May run on a HID client's thread,
        // including during asynchronous stop of an old child.
        PaganiMotionDevice::Demand wake;
    };
    PaganiMotionSession() = default;
    PaganiMotionSession(const PaganiMotionSession &) = delete;
    PaganiMotionSession &operator=(const PaganiMotionSession &) = delete;
    bool start(IOService *owner, const Transport &transport, const SfxAxes (&axes)[3]);
    void stop();
    // Apply the latest authoritative snapshot in worker order.
    void server(bool up, uint32_t node, uint32_t port, uint32_t instance, uint32_t generation);
    // The provider stamps each queued packet with the current generation and
    // its Mach arrival time. Batched samples share that packet's arrival time.
    void receive(uint32_t generation, unsigned conn, uint32_t node, uint32_t port,
                 const uint8_t *data, uint32_t length, AbsoluteTime receivedAt);
    uint32_t tick(); // milliseconds until the next timer deadline

private:
    IOService *owner = nullptr;
    Transport transport{};
    SnsCore core{};
    SnsOps ops{};
    PaganiMotionDevice *devices[3]{};
    uint64_t retryAt[3]{};
    AbsoluteTime arrival = 0;
    void retire(unsigned kind);
    void synchronize();
    static void sample(void *context, const SnsSample *sample);
};
