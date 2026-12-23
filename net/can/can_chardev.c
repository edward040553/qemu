/*
 * Frame-level CAN transport over a QEMU character stream.
 * Wire record: "CAN1", big-endian CAN ID, DLC, flags, two zero bytes,
 * then 64 payload bytes. See docs/interop/can-chardev.md.
 * SPDX-License-Identifier: GPL-2.0-or-later
 */
#include "qemu/osdep.h"
#include "chardev/char-fe.h"
#include "net/can_host.h"
#include "qapi/error.h"
#include "qemu/bswap.h"
#include "qemu/module.h"

#define TYPE_CAN_HOST_CHARDEV "can-host-chardev"
OBJECT_DECLARE_SIMPLE_TYPE(CanHostChardev, CAN_HOST_CHARDEV)

#define RECORD_SIZE 76
#define QUEUE_SIZE 64

struct CanHostChardev {
    CanHostState parent;
    CharFrontend chr;
    char *chr_name;
    uint8_t input[RECORD_SIZE], output[QUEUE_SIZE][RECORD_SIZE];
    unsigned input_used, head, count, offset;
    guint watch;
    uint64_t rx_frames, tx_frames, rx_invalid, tx_dropped;
};

static void can_chardev_flush(CanHostChardev *s);

static void can_chardev_clear(CanHostChardev *s)
{
    if (s->watch) {
        g_source_remove(s->watch);
        s->watch = 0;
    }
    s->tx_dropped += s->count;
    s->input_used = s->head = s->count = s->offset = 0;
}

static gboolean can_chardev_writable(void *unused, GIOCondition condition,
                                     void *opaque)
{
    CanHostChardev *s = opaque;
    s->watch = 0;
    if (condition & G_IO_HUP) {
        can_chardev_clear(s);
    } else {
        can_chardev_flush(s);
    }
    return G_SOURCE_REMOVE;
}

static void can_chardev_flush(CanHostChardev *s)
{
    if (s->watch) {
        g_source_remove(s->watch);
        s->watch = 0;
    }
    while (s->count && qemu_chr_fe_backend_open(&s->chr)) {
        int written = qemu_chr_fe_write(&s->chr, s->output[s->head] + s->offset,
                                        RECORD_SIZE - s->offset);
        if (written <= 0) {
            s->watch = qemu_chr_fe_add_watch(&s->chr, G_IO_OUT | G_IO_HUP,
                                             can_chardev_writable, s);
            if (!s->watch) {
                can_chardev_clear(s);
            }
            return;
        }
        s->offset += written;
        if (s->offset == RECORD_SIZE) {
            s->offset = 0;
            s->head = (s->head + 1) % QUEUE_SIZE;
            s->count--;
            s->tx_frames++;
        }
    }
}

static bool can_chardev_can_receive(CanBusClientState *client)
{
    CanHostChardev *s = CAN_HOST_CHARDEV(container_of(client, CanHostState,
                                                     bus_client));
    return qemu_chr_fe_backend_open(&s->chr) && s->count < QUEUE_SIZE;
}

static ssize_t can_chardev_receive(CanBusClientState *client,
                                   const qemu_can_frame *frames, size_t count)
{
    CanHostChardev *s = CAN_HOST_CHARDEV(container_of(client, CanHostState,
                                                     bus_client));
    size_t accepted = 0;
    for (size_t i = 0; i < count; i++) {
        const qemu_can_frame *frame = &frames[i];
        unsigned length;
        uint8_t *record;
        if (!can_chardev_can_receive(client)) {
            break;
        }
        if (frame->flags & ~(QEMU_CAN_FRMF_TYPE_FD | QEMU_CAN_FRMF_BRS |
                             QEMU_CAN_FRMF_ESI)) {
            continue;
        }
        record = s->output[(s->head + s->count) % QUEUE_SIZE];
        memset(record, 0, RECORD_SIZE);
        memcpy(record, "CAN1", 4);
        stl_be_p(record + 4, frame->can_id);
        record[8] = frame->flags & QEMU_CAN_FRMF_TYPE_FD ?
                    can_len2dlc(frame->can_dlc) : frame->can_dlc & 15;
        record[9] = frame->flags;
        length = frame->can_id & QEMU_CAN_RTR_FLAG ? 0 :
                 MIN(frame->can_dlc,
                     frame->flags & QEMU_CAN_FRMF_TYPE_FD ? 64 : 8);
        memcpy(record + 12, frame->data, length);
        uint64_t dropped = s->tx_dropped;
        s->count++;
        can_chardev_flush(s);
        if (s->tx_dropped != dropped) {
            break;
        }
        accepted++;
    }
    return accepted;
}

static CanBusClientInfo can_chardev_client_info = {
    .can_receive = can_chardev_can_receive,
    .receive = can_chardev_receive,
};

static int can_chardev_can_read(void *opaque)
{
    CanHostChardev *s = opaque;
    return RECORD_SIZE - s->input_used;
}

static void can_chardev_read(void *opaque, const uint8_t *data, int size)
{
    CanHostChardev *s = opaque;
    qemu_can_frame frame = { 0 };
    memcpy(s->input + s->input_used, data, size);
    s->input_used += size;
    /* Search for the next record boundary after malformed input. */
    while (s->input_used >= 4 && memcmp(s->input, "CAN1", 4)) {
        s->input_used--;
        memmove(s->input, s->input + 1, s->input_used);
        s->rx_invalid++;
    }
    if (s->input_used != RECORD_SIZE) {
        return;
    }
    s->input_used = 0;
    frame.can_id = ldl_be_p(s->input + 4);
    frame.can_dlc = s->input[8];
    frame.flags = s->input[9];
    if (frame.can_dlc > 15 || s->input[10] || s->input[11] ||
        (frame.flags & ~(QEMU_CAN_FRMF_TYPE_FD | QEMU_CAN_FRMF_BRS |
                          QEMU_CAN_FRMF_ESI)) ||
        (frame.can_id & QEMU_CAN_ERR_FLAG) ||
        (!(frame.can_id & QEMU_CAN_EFF_FLAG) &&
         (frame.can_id & QEMU_CAN_EFF_MASK) > QEMU_CAN_SFF_MASK) ||
        ((frame.flags & QEMU_CAN_FRMF_TYPE_FD) ?
         (frame.can_id & QEMU_CAN_RTR_FLAG) : frame.flags)) {
        s->rx_invalid++;
        return;
    }
    memcpy(frame.data, s->input + 12, sizeof(frame.data));
    if (frame.flags & QEMU_CAN_FRMF_TYPE_FD) {
        frame.can_dlc = can_dlc2len(frame.can_dlc);
    }
    s->rx_frames++;
    can_bus_client_send(&s->parent.bus_client, &frame, 1);
}

static void can_chardev_event(void *opaque, QEMUChrEvent event)
{
    if (event == CHR_EVENT_CLOSED || event == CHR_EVENT_OPENED) {
        /* Never carry a partial record or queued frames into a new connection. */
        can_chardev_clear(opaque);
    }
}

static void can_chardev_connect(CanHostState *host, Error **errp)
{
    CanHostChardev *s = CAN_HOST_CHARDEV(host);
    Chardev *chr = s->chr_name ? qemu_chr_find(s->chr_name) : NULL;
    if (!chr) {
        error_setg(errp, "can-host-chardev requires an existing 'chardev'");
        return;
    }
    if (!qemu_chr_fe_init(&s->chr, chr, errp)) {
        return;
    }
    host->bus_client.info = &can_chardev_client_info;
    host->bus_client.fd_mode = true;
    qemu_chr_fe_set_handlers(&s->chr, can_chardev_can_read, can_chardev_read,
                             can_chardev_event, NULL, s, NULL, true);
}

static void can_chardev_disconnect(CanHostState *host)
{
    CanHostChardev *s = CAN_HOST_CHARDEV(host);
    can_chardev_clear(s);
    qemu_chr_fe_deinit(&s->chr, false);
}

static char *can_chardev_get(Object *obj, Error **errp)
{
    return g_strdup(CAN_HOST_CHARDEV(obj)->chr_name);
}

static void can_chardev_set(Object *obj, const char *value, Error **errp)
{
    CanHostChardev *s = CAN_HOST_CHARDEV(obj);
    if (qemu_chr_fe_backend_connected(&s->chr)) {
        error_setg(errp, "Cannot change chardev after connecting the CAN backend");
        return;
    }
    g_free(s->chr_name);
    s->chr_name = g_strdup(value);
}

static void can_chardev_finalize(Object *obj)
{
    can_chardev_disconnect(CAN_HOST(obj));
    g_free(CAN_HOST_CHARDEV(obj)->chr_name);
}

static void can_chardev_class_init(ObjectClass *klass, const void *data)
{
    CanHostClass *host = CAN_HOST_CLASS(klass);
    host->connect = can_chardev_connect;
    host->disconnect = can_chardev_disconnect;
    object_class_property_add_str(klass, "chardev", can_chardev_get, can_chardev_set);
}

static void can_chardev_init(Object *obj)
{
    CanHostChardev *s = CAN_HOST_CHARDEV(obj);
    object_property_add_uint64_ptr(obj, "rx-frames", &s->rx_frames, OBJ_PROP_FLAG_READ);
    object_property_add_uint64_ptr(obj, "tx-frames", &s->tx_frames, OBJ_PROP_FLAG_READ);
    object_property_add_uint64_ptr(obj, "rx-invalid", &s->rx_invalid, OBJ_PROP_FLAG_READ);
    object_property_add_uint64_ptr(obj, "tx-dropped", &s->tx_dropped, OBJ_PROP_FLAG_READ);
}

static const TypeInfo can_chardev_info = {
    .name = TYPE_CAN_HOST_CHARDEV,
    .parent = TYPE_CAN_HOST,
    .instance_size = sizeof(CanHostChardev),
    .class_init = can_chardev_class_init,
    .instance_init = can_chardev_init,
    .instance_finalize = can_chardev_finalize,
};

static void can_chardev_register_types(void)
{
    type_register_static(&can_chardev_info);
}
type_init(can_chardev_register_types);
