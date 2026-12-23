/* SPDX-License-Identifier: GPL-2.0-or-later */
#include "qemu/osdep.h"
#include "chardev/char.h"
#include "net/can_emu.h"
#include "qapi/error.h"
#include "qemu/bswap.h"
#include "qemu/config-file.h"
#include "qemu/main-loop.h"
#include "qemu/module.h"
#include "qemu/option.h"
#include "qemu/sockets.h"
#include "qom/object_interfaces.h"
#include "system/system.h"

typedef struct Probe {
    CanBusClientState client;
    qemu_can_frame frame;
    unsigned received;
} Probe;

typedef struct Fixture {
    CanBusState *bus;
    Object *peer;
    Chardev *chr;
    Probe probe;
    int fd;
} Fixture;

static bool probe_ready(CanBusClientState *client)
{
    return true;
}

static ssize_t probe_receive(CanBusClientState *client,
                             const qemu_can_frame *frames, size_t count)
{
    Probe *probe = container_of(client, Probe, client);
    g_assert_cmpuint(count, ==, 1);
    probe->frame = frames[0];
    probe->received++;
    return count;
}

static CanBusClientInfo probe_info = {
    .can_receive = probe_ready, .receive = probe_receive,
};

static void fixture_init(Fixture *f)
{
    int pair[2], buffer = 1024;
    g_assert_cmpint(socketpair(AF_UNIX, SOCK_STREAM, 0, pair), ==, 0);
    g_assert_cmpint(setsockopt(pair[1], SOL_SOCKET, SO_SNDBUF,
                             &buffer, sizeof(buffer)), ==, 0);
    g_autofree char *options = g_strdup_printf("socket,id=canwire,fd=%d", pair[1]);
    QemuOpts *opts = qemu_opts_parse(&qemu_chardev_opts, options, true, &error_abort);
    f->fd = pair[0];
    f->chr = qemu_chr_new_from_opts(opts, NULL, &error_abort);
    qemu_opts_del(opts);
    g_assert_nonnull(f->chr);
    f->bus = CAN_BUS(object_new(TYPE_CAN_BUS));
    object_property_add_child(object_get_objects_root(), "canbus", OBJECT(f->bus));
    f->peer = object_new("can-host-chardev");
    object_property_add_child(object_get_objects_root(), "canpeer", f->peer);
    object_property_set_link(f->peer, "canbus", OBJECT(f->bus), &error_abort);
    object_property_set_str(f->peer, "chardev", "canwire", &error_abort);
    g_assert_true(user_creatable_complete(USER_CREATABLE(f->peer), &error_abort));
    f->probe.client.info = &probe_info;
    f->probe.client.fd_mode = true;
    can_bus_insert_client(f->bus, &f->probe.client);
}

static void fixture_cleanup(Fixture *f)
{
    can_bus_remove_client(&f->probe.client);
    object_unparent(f->peer);
    object_unref(f->peer);
    object_unparent(OBJECT(f->bus));
    object_unref(OBJECT(f->bus));
    object_unparent(OBJECT(f->chr));
    close(f->fd);
}

static void test_fd_byte_lengths(void)
{
    const unsigned lengths[] = { 0, 1, 2, 3, 4, 5, 6, 7, 8,
                                  12, 16, 20, 24, 32, 48, 64 };
    Fixture f = { 0 };
    fixture_init(&f);
    for (unsigned dlc = 0; dlc < ARRAY_SIZE(lengths); dlc++) {
        qemu_can_frame frame = {
            .can_id = 0x801abcde, .can_dlc = lengths[dlc],
            .flags = QEMU_CAN_FRMF_TYPE_FD | QEMU_CAN_FRMF_BRS | QEMU_CAN_FRMF_ESI,
        };
        uint8_t record[76];
        for (unsigned i = 0; i < frame.can_dlc; i++) {
            frame.data[i] = i ^ 0x5a;
        }
        /* The native QEMU bus API, independent of the TC4 register model. */
        g_assert_cmpint(can_bus_client_send(&f.probe.client, &frame, 1), ==, 1);
        GPollFD pollfd = { .fd = f.fd, .events = G_IO_IN };
        g_assert_cmpint(g_poll(&pollfd, 1, 2000), ==, 1);
        g_assert_cmpint(recv(f.fd, record, sizeof(record), MSG_WAITALL), ==, sizeof(record));
        g_assert_cmpmem(record, 4, "CAN1", 4);
        g_assert_cmphex((uint32_t)ldl_be_p(record + 4), ==, frame.can_id);
        g_assert_cmpuint(record[8], ==, dlc);
        g_assert_cmpuint(record[9], ==, 0x13);
        g_assert_cmpmem(record + 12, 64, frame.data, 64);
        g_assert_cmpint(send(f.fd, record, sizeof(record), 0), ==, sizeof(record));
        int64_t deadline = g_get_monotonic_time() + 2000000;
        while (f.probe.received <= dlc && g_get_monotonic_time() < deadline) {
            main_loop_wait(true);
        }
        g_assert_cmpuint(f.probe.received, ==, dlc + 1);
        g_assert_cmpuint(f.probe.frame.can_dlc, ==, lengths[dlc]);
        g_assert_cmphex(f.probe.frame.flags, ==, frame.flags);
        g_assert_cmpmem(f.probe.frame.data, 64, frame.data, 64);
    }
    fixture_cleanup(&f);
}

static void test_backpressure(void)
{
    Fixture f = { 0 };
    qemu_can_frame frame = { .can_id = 0x321, .can_dlc = 64,
                             .flags = QEMU_CAN_FRMF_TYPE_FD };
    unsigned accepted = 0, drained = 0;
    uint8_t records[4096];
    g_autoptr(GByteArray) captured = g_byte_array_new();
    fixture_init(&f);
    for (; accepted < 10000; accepted++) {
        frame.data[0] = accepted & 255;
        if (can_bus_client_send(&f.probe.client, &frame, 1) != 1) {
            break;
        }
    }
    g_assert_cmpuint(accepted, >=, 64);
    g_assert_cmpuint(accepted, <, 10000);
    g_assert_cmpint(fcntl(f.fd, F_SETFL, fcntl(f.fd, F_GETFL) | O_NONBLOCK), ==, 0);
    int64_t deadline = g_get_monotonic_time() + 2000000;
    while (drained < accepted * 76 && g_get_monotonic_time() < deadline) {
        ssize_t length = recv(f.fd, records, sizeof(records), 0);
        if (length > 0) {
            drained += length;
            g_byte_array_append(captured, records, length);
        }
        main_loop_wait(true);
    }
    g_assert_cmpuint(drained, ==, accepted * 76);
    for (unsigned i = 0; i < accepted; i++) {
        uint8_t *record = captured->data + i * 76;
        g_assert_cmpmem(record, 4, "CAN1", 4);
        g_assert_cmpuint(record[8], ==, 15);
        g_assert_cmpuint(record[12], ==, i & 255);
    }
    g_assert_cmpuint(object_property_get_uint(f.peer, "tx-frames", &error_abort), ==, accepted);
    g_assert_cmpuint(object_property_get_uint(f.peer, "tx-dropped", &error_abort), ==, 0);
    g_assert_cmpint(can_bus_client_send(&f.probe.client, &frame, 1), ==, 1);
    fixture_cleanup(&f);
}

typedef struct BridgePort {
    CanBusClientState client;
    struct BridgePort *other;
    unsigned *forward_count;
} BridgePort;

static ssize_t bridge_receive(CanBusClientState *client,
                              const qemu_can_frame *frames, size_t count)
{
    BridgePort *port = container_of(client, BridgePort, client);
    int accepted = 0;

    for (size_t i = 0; i < count; i++) {
        /* Bound a broken forwarding implementation instead of overflowing
         * the host stack when a bridge closes a cycle. */
        g_assert_cmpuint(++*port->forward_count, <, 64);
        accepted |= can_bus_client_send(&port->other->client, &frames[i], 1) > 0;
    }
    return accepted;
}

static CanBusClientInfo bridge_info = {
    .can_receive = probe_ready, .receive = bridge_receive,
};

static void bridge_connect(BridgePort ports[2], CanBusState *a, CanBusState *b,
                           unsigned *forward_count)
{
    for (unsigned i = 0; i < 2; i++) {
        ports[i].client.info = &bridge_info;
        ports[i].other = &ports[1 - i];
        ports[i].forward_count = forward_count;
        can_bus_insert_client(i ? b : a, &ports[i].client);
    }
}

static void test_forward_cycle(void)
{
    CanBusState *buses[3];
    BridgePort bridges[4][2] = { 0 };
    Probe sender = { .client.info = &probe_info };
    Probe receiver = { .client.info = &probe_info };
    unsigned forwards = 0;
    qemu_can_frame frames[2] = { {
        .can_id = 0x123, .can_dlc = 64, .flags = QEMU_CAN_FRMF_TYPE_FD,
    } };

    for (unsigned i = 0; i < ARRAY_SIZE(buses); i++) {
        buses[i] = CAN_BUS(object_new(TYPE_CAN_BUS));
    }
    for (unsigned i = 0; i < 64; i++) {
        frames[0].data[i] = i ^ 0xa5;
    }
    frames[1] = frames[0];
    bridge_connect(bridges[0], buses[0], buses[1], &forwards);
    bridge_connect(bridges[1], buses[1], buses[2], &forwards);
    bridge_connect(bridges[2], buses[2], buses[0], &forwards);
    bridge_connect(bridges[3], buses[0], buses[1], &forwards);
    can_bus_insert_client(buses[0], &sender.client);
    /* Bridges and a cycle do not acknowledge their own forwarded frame. */
    g_assert_cmpint(can_bus_client_send(&sender.client, frames, 1), ==, 0);
    g_assert_cmpuint(sender.received, ==, 0);
    can_bus_insert_client(buses[2], &receiver.client);
    for (unsigned repeat = 0; repeat < 2; repeat++) {
        forwards = 0;
        g_assert_cmpint(can_bus_client_send(&sender.client, frames, 2), ==, 1);
        g_assert_cmpuint(receiver.received, ==, 2 * (repeat + 1));
        g_assert_cmpuint(sender.received, ==, 0);
        g_assert_cmpmem(receiver.frame.data, 64, frames[0].data, 64);
    }
    can_bus_remove_client(&sender.client);
    can_bus_remove_client(&receiver.client);
    for (unsigned i = 0; i < ARRAY_SIZE(bridges); i++) {
        can_bus_remove_client(&bridges[i][0].client);
        can_bus_remove_client(&bridges[i][1].client);
    }
    for (unsigned i = 0; i < ARRAY_SIZE(buses); i++) {
        object_unref(OBJECT(buses[i]));
    }
}

typedef struct Responder {
    CanBusClientState client;
    unsigned requests;
} Responder;

static ssize_t responder_receive(CanBusClientState *client,
                                 const qemu_can_frame *frames, size_t count)
{
    Responder *responder = container_of(client, Responder, client);
    qemu_can_frame reply = { .can_id = 0x456, .can_dlc = 1 };

    g_assert_cmpuint(count, ==, 1);
    g_assert_cmphex(frames[0].can_id, ==, 0x123);
    reply.data[0] = ++responder->requests;
    g_assert_cmpint(can_bus_client_send(client, &reply, 1), ==, 1);
    return 1;
}

static CanBusClientInfo responder_info = {
    .can_receive = probe_ready, .receive = responder_receive,
};

static void test_forward_response(void)
{
    CanBusState *a = CAN_BUS(object_new(TYPE_CAN_BUS));
    CanBusState *b = CAN_BUS(object_new(TYPE_CAN_BUS));
    BridgePort bridges[2][2] = { 0 };
    Probe sender = { .client.info = &probe_info };
    Responder responder = { .client.info = &responder_info };
    qemu_can_frame requests[2] = { { .can_id = 0x123 }, { .can_id = 0x123 } };
    unsigned forwards = 0;

    bridge_connect(bridges[0], a, b, &forwards);
    bridge_connect(bridges[1], a, b, &forwards);
    can_bus_insert_client(a, &sender.client);
    can_bus_insert_client(b, &responder.client);
    g_assert_cmpint(can_bus_client_send(&sender.client, requests, 2), ==, 1);
    g_assert_cmpuint(responder.requests, ==, 2);
    g_assert_cmpuint(sender.received, ==, 2);
    g_assert_cmphex(sender.frame.can_id, ==, 0x456);
    g_assert_cmpuint(sender.frame.data[0], ==, 2);
    can_bus_remove_client(&sender.client);
    can_bus_remove_client(&responder.client);
    for (unsigned i = 0; i < ARRAY_SIZE(bridges); i++) {
        can_bus_remove_client(&bridges[i][0].client);
        can_bus_remove_client(&bridges[i][1].client);
    }
    object_unref(OBJECT(a));
    object_unref(OBJECT(b));
}

int main(int argc, char **argv)
{
    qemu_init_main_loop(&error_abort);
    socket_init();
    g_test_init(&argc, &argv, NULL);
    module_call_init(MODULE_INIT_QOM);
    qemu_add_opts(&qemu_chardev_opts);
    g_test_add_func("/can-chardev/fd-byte-lengths", test_fd_byte_lengths);
    g_test_add_func("/can-chardev/backpressure", test_backpressure);
    g_test_add_func("/can-bus/forward-cycle", test_forward_cycle);
    g_test_add_func("/can-bus/forward-response", test_forward_response);
    return g_test_run();
}
