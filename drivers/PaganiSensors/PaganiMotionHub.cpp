// SPDX-License-Identifier: BSD-2-Clause-Patent
#include "PaganiAdsp.h"
#include "PaganiMotionSession.h"
#include <IOKit/IOWorkLoop.h>
#include <kern/clock.h>
#include <kern/thread.h>
#include <pexpert/pexpert.h>

class PaganiMotionHub : public IOService {
    OSDeclareDefaultStructors(PaganiMotionHub)
public:
    bool start(IOService *provider) override;
    void stop(IOService *provider) override;
    void free() override;
    IOWorkLoop *getWorkLoop() const override { return workLoop; }
private:
    IOWorkLoop *workLoop = nullptr;
    PaganiMotionSession session;
    PaganiAdspQrtrGroup *group = nullptr;
    unsigned pending = 0, stopping = 0;

    static void signal(void *context);
    static void threadMain(void *context, wait_result_t);
    void run();
};

OSDefineMetaClassAndStructors(PaganiMotionHub, IOService)

void PaganiMotionHub::signal(void *context) {
    auto *hub = static_cast<PaganiMotionHub *>(context);
    __atomic_store_n(&hub->pending, 1u, __ATOMIC_RELEASE);
    thread_wakeup((event_t)&hub->pending);
}

bool PaganiMotionHub::start(IOService *provider) {
    unsigned enabled = 0;
    if (!PE_parse_boot_argn("pagani-adsp", &enabled, sizeof(enabled)) || enabled != 1) return false;
    SfxAxes axes[3]{};
    char map[64]{};
    if (PE_parse_boot_argn("pagani-sensors-axes", map, sizeof(map)) &&
        sfx_axes_parse(map, &axes[0], &axes[1], &axes[2]) != 0) return false;
    if (!IOService::start(provider)) return false;

    workLoop = IOWorkLoop::workLoop();
    PaganiMotionSession::Transport transport{
        [](IOService *) -> uint64_t {
            uint64_t ns;
            absolutetime_to_nanoseconds(mach_absolute_time(), &ns);
            return ns / 1000000;
        },
        [](IOService *owner, uint32_t generation, unsigned conn, uint32_t node, uint32_t port,
           const uint8_t *data, uint32_t length) {
            return pagani_adsp_qrtr_group_send(static_cast<PaganiMotionHub *>(owner)->group,
                                               conn, generation, node, port, data, length);
        },
        [](IOService *owner, unsigned) { signal(static_cast<PaganiMotionHub *>(owner)); },
    };
    if (!workLoop || !session.start(this, transport, axes)) {
        IOService::stop(provider);
        return false;
    }
    thread_t thread;
    retain();
    if (kernel_thread_start(threadMain, this, &thread) != KERN_SUCCESS) {
        session.stop();
        IOService::stop(provider);
        release();
        return false;
    }
    thread_deallocate(thread);
    return true;
}

void PaganiMotionHub::threadMain(void *context, wait_result_t) {
    auto *hub = static_cast<PaganiMotionHub *>(context);
    thread_set_thread_name(current_thread(), "pagani-motion");
    hub->run();
    hub->release();
    thread_terminate(current_thread());
}

void PaganiMotionHub::run() {
    for (;;) {
        // Clear the wake before reading the authoritative inbox and HID demand.
        __atomic_exchange_n(&pending, 0u, __ATOMIC_ACQ_REL);
        if (__atomic_load_n(&stopping, __ATOMIC_ACQUIRE)) break;
        if (!group) group = pagani_adsp_qrtr_group_open(SSC_QMI_SERVICE, PAGANI_ADSP_QRTR_ANY, 4,
                                                       mach_absolute_time, signal, this);
        uint32_t delay = 1000;
        if (group) {
            unsigned drained = 0;
            while (drained < PaganiAdspQrtrQueueDepth && !__atomic_load_n(&stopping, __ATOMIC_ACQUIRE)) {
                PaganiAdspQrtrServer server;
                PaganiAdspQrtrPacket packet;
                bool up = pagani_adsp_qrtr_group_poll(group, &server, &packet);
                session.server(up, server.node, server.port, server.instance, server.generation);
                if (!packet.length) break;
                session.receive(server.generation, packet.connection, server.node, server.port,
                                packet.bytes, packet.length, packet.timestamp);
                ++drained;
            }
            if (__atomic_load_n(&stopping, __ATOMIC_ACQUIRE)) break;
            delay = session.tick();
            if (drained == PaganiAdspQrtrQueueDepth) continue;
        }
        assert_wait_timeout((event_t)&pending, THREAD_UNINT, delay ? delay : 1, kMillisecondScale);
        if (__atomic_load_n(&pending, __ATOMIC_ACQUIRE))
            clear_wait(current_thread(), THREAD_AWAKENED);
        else
            thread_block(THREAD_CONTINUE_NULL);
    }
    session.stop();
    pagani_adsp_qrtr_group_close(group);
    group = nullptr;
}

void PaganiMotionHub::stop(IOService *provider) {
    __atomic_store_n(&stopping, 1u, __ATOMIC_RELEASE);
    signal(this);
    IOService::stop(provider);
}

void PaganiMotionHub::free() {
    if (workLoop) workLoop->release();
    IOService::free();
}
