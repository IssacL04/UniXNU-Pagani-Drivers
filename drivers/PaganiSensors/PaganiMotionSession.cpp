// SPDX-License-Identifier: BSD-2-Clause-Patent
#include "PaganiMotionSession.h"

bool PaganiMotionSession::start(IOService *provider, const Transport &callbacks, const SfxAxes (&axes)[3]) {
    if (owner || !provider || !callbacks.milliseconds || !callbacks.send || !callbacks.wake) return false;
    owner = provider;
    transport = callbacks;
    ops.context = this;
    ops.now_ms = [](void *context) {
        auto *session = static_cast<PaganiMotionSession *>(context);
        return session->transport.milliseconds(session->owner);
    };
    ops.send = [](void *context, unsigned conn, uint32_t node, uint32_t port, const uint8_t *data, uint32_t length) {
        auto *session = static_cast<PaganiMotionSession *>(context);
        return session->transport.send(session->owner, session->core.generation, conn, node, port, data, length);
    };
    ops.sample = sample;
    SnsConfig config{};
    config.mode = 3;
    constexpr char types[][SSC_TYPE_MAX] = {"accel", "gyro", "mag"};
    for (unsigned kind = 0; kind < 3; ++kind) {
        config.axes[kind] = axes[kind];
        __builtin_memcpy(config.type[kind], types[kind], SSC_TYPE_MAX);
    }
    sns_core_init(&core, &ops, &config);
    return true;
}

void PaganiMotionSession::retire(unsigned kind) {
    auto *device = devices[kind];
    devices[kind] = nullptr;
    retryAt[kind] = 0;
    if (device) {
        device->terminate(kIOServiceRequired);
        device->release();
    }
}

void PaganiMotionSession::stop() {
    if (!owner) return;
    server(false, 0, 0, 0, core.generation);
    owner = nullptr;
}

void PaganiMotionSession::server(bool up, uint32_t node, uint32_t port, uint32_t instance, uint32_t generation) {
    if (!owner) return;
    if (core.up && (!up || core.node != node || core.port != port || core.instance != instance || core.generation != generation)) {
        // Take the old service offline before dropping its interval requests.
        sns_core_server(&core, 0, 0, 0, 0, generation);
        for (unsigned kind = 0; kind < 3; ++kind) {
            retire(kind);
            sns_core_demand(&core, kind, 0);
        }
    }
    if (up) sns_core_server(&core, 1, node, port, instance, generation);
}

void PaganiMotionSession::synchronize() {
    const auto now = transport.milliseconds(owner);
    for (unsigned kind = 0; kind < 3; ++kind) {
        const auto &sensor = core.sensor[kind];
        if (!sensor.found || sensor.failed) {
            retire(kind);
            sns_core_demand(&core, kind, 0);
            continue;
        }
        if (!devices[kind] && now >= retryAt[kind]) {
            auto *device = PaganiMotionDevice::withSensor(kind, transport.wake);
            if (device) {
                if (device->attach(owner)) {
                    if (device->start(owner)) devices[kind] = device;
                    else device->detach(owner); // IOHIDDevice::start already stopped it.
                }
                if (!devices[kind]) device->release();
            }
            retryAt[kind] = devices[kind] ? 0 : now + 1000;
        }
        if (devices[kind]) sns_core_demand(&core, kind, devices[kind]->intervalMicroseconds());
    }
}

void PaganiMotionSession::sample(void *context, const SnsSample *sample) {
    auto *self = static_cast<PaganiMotionSession *>(context);
    if (sample->kind >= 3) return;
    auto *device = self->devices[sample->kind];
    if (device && self->arrival && !self->core.sensor[sample->kind].failed && device->intervalMicroseconds())
        device->submit(*sample, self->arrival);
}

void PaganiMotionSession::receive(uint32_t generation, unsigned conn, uint32_t node, uint32_t port,
                                  const uint8_t *data, uint32_t length, AbsoluteTime receivedAt) {
    if (!owner || !core.up || generation != core.generation || conn > 3 || !data) return;
    arrival = receivedAt;
    sns_core_receive(&core, conn, node, port, data, length);
    arrival = 0;
    synchronize();
}

uint32_t PaganiMotionSession::tick() {
    if (!owner) return 60000;
    sns_core_tick(&core);
    synchronize();
    auto delay = sns_core_idle_ms(&core);
    const auto now = transport.milliseconds(owner);
    for (auto deadline : retryAt) {
        if (!deadline) continue;
        const auto left = deadline > now ? deadline - now : 1;
        if (left < delay) delay = static_cast<uint32_t>(left);
    }
    return delay;
}
