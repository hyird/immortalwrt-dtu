// SPDX-License-Identifier: GPL-2.0-only
#ifndef DTU_IO_TRANSPORT_H
#define DTU_IO_TRANSPORT_H

/* Only the transport process owns libubus or a deferred request. The owner
 * exchanges bounded SOCK_SEQPACKET records, never pointers or descriptors. */
#define WORKER_FD 3
#define REQUEST_SLOTS 8
#define NOTICE_SLOT REQUEST_SLOTS

enum operation {
	REGISTERED, RECEIVING, RECEIVED, SUBSCRIPTION, DELIVERED,
	STATUS, SET_OUTPUT, RELOAD,
};
struct command {
	enum operation op;
	unsigned int slot, index;
	bool value;
};
struct response {
	unsigned int slot;
	int status; /* For NOTICE_SLOT: changed (1) or lease renewal (0). */
};

static struct ubus_context *bus;
static struct ubus_object object;
static struct {
	struct ubus_request_data request;
	bool active;
} pending[REQUEST_SLOTS];

static void send_command(struct command cmd)
{
	if (send(WORKER_FD, &cmd, sizeof(cmd), MSG_DONTWAIT | MSG_NOSIGNAL) != sizeof(cmd))
		_exit(1);
}

static void subscribers_changed(struct ubus_context *ctx, struct ubus_object *obj)
{
	(void)ctx;
	send_command((struct command){.op = SUBSCRIPTION, .value = obj->has_subscribers});
}

enum { SET_CHANNEL, SET_VALUE, SET_COUNT };
static const struct blobmsg_policy set_policy[SET_COUNT] = {
	[SET_CHANNEL] = {.name = "channel", .type = BLOBMSG_TYPE_STRING},
	[SET_VALUE] = {.name = "value", .type = BLOBMSG_TYPE_BOOL},
};

static int forward_request(struct ubus_context *ctx, struct ubus_object *obj,
			   struct ubus_request_data *request, const char *method,
			   struct blob_attr *message)
{
	(void)obj;
	struct command cmd = {.op = STATUS};
	if (!strcmp(method, "set_output")) {
		struct blob_attr *args[SET_COUNT];
		if (!message)
			return UBUS_STATUS_INVALID_ARGUMENT;
		blobmsg_parse(set_policy, SET_COUNT, args, blob_data(message), blob_len(message));
		if (!args[SET_CHANNEL] || !args[SET_VALUE] || blobmsg_get_u8(args[SET_VALUE]) > 1)
			return UBUS_STATUS_INVALID_ARGUMENT;
		for (; cmd.index < OUTPUTS; cmd.index++)
			if (!strcmp(blobmsg_get_string(args[SET_CHANNEL]), outputs[cmd.index].id))
				break;
		if (cmd.index == OUTPUTS)
			return UBUS_STATUS_INVALID_ARGUMENT;
		cmd.op = SET_OUTPUT;
		cmd.value = blobmsg_get_u8(args[SET_VALUE]);
	} else if (!strcmp(method, "reload")) {
		cmd.op = RELOAD;
	}
	for (; cmd.slot < REQUEST_SLOTS; cmd.slot++) {
		if (pending[cmd.slot].active)
			continue;
		ubus_defer_request(ctx, request, &pending[cmd.slot].request);
		pending[cmd.slot].active = true;
		send_command(cmd);
		return UBUS_STATUS_OK;
	}
	return UBUS_STATUS_NO_MEMORY;
}

static const struct ubus_method methods[] = {
	UBUS_METHOD_NOARG("status", forward_request),
	UBUS_METHOD("set_output", forward_request, set_policy),
	UBUS_METHOD_NOARG("reload", forward_request),
};
static struct ubus_object_type object_type = UBUS_OBJECT_TYPE("dtu.io", methods);
static struct ubus_object object = {
	.name = "dtu.io", .type = &object_type,
	.subscribe_cb = subscribers_changed,
	.methods = methods, .n_methods = ARRAY_SIZE(methods),
};

static void deliver(struct uloop_fd *fd, unsigned int events)
{
	(void)events;
	struct {
		struct response header;
		uint32_t data[2048];
	} packet;
	ssize_t n = recv(fd->fd, &packet, sizeof(packet), MSG_TRUNC | MSG_DONTWAIT);
	if (n < 0 && (errno == EAGAIN || errno == EINTR))
		return;
	if (n < (ssize_t)sizeof(packet.header) || n > (ssize_t)sizeof(packet))
		_exit(1);
	unsigned int slot = packet.header.slot;
	if (slot == NOTICE_SLOT) {
		if (object.has_subscribers &&
		    ubus_notify(bus, &object, packet.header.status ? "changed" : "alive", NULL, -1))
			_exit(1);
	} else {
		if (slot >= REQUEST_SLOTS || !pending[slot].active)
			_exit(1);
		struct ubus_request_data *req = &pending[slot].request;
		size_t size = (size_t)n - sizeof(packet.header);
		struct blob_attr *data = (struct blob_attr *)packet.data;
		if (size && (size < sizeof(*data) || blob_raw_len(data) != size ||
			     ubus_send_reply(bus, req, data)))
			_exit(1);
		ubus_complete_deferred_request(bus, req, packet.header.status);
		pending[slot].active = false;
	}
	send_command((struct command){.op = DELIVERED, .slot = slot});
}

/* Even reading a partial frame or rejecting an unknown method can block
 * inside libubus. Cover its entire dispatch, not just our method callbacks. */
static void dispatch(struct uloop_fd *fd, unsigned int events)
{
	(void)events;
	if (fd->eof || fd->error)
		_exit(1);
	send_command((struct command){.op = RECEIVING});
	ubus_handle_event(bus);
	if (bus->sock.eof)
		_exit(1);
	send_command((struct command){.op = RECEIVED});
}

static int run_transport(void)
{
	struct uloop_fd ipc = {.fd = WORKER_FD, .cb = deliver};
	struct uloop_fd incoming = {.cb = dispatch};
	if (uloop_init() || !(bus = ubus_connect(NULL)) || ubus_add_object(bus, &object))
		return 1;
	incoming.fd = bus->sock.fd;
	if (uloop_fd_add(&incoming, ULOOP_READ) || uloop_fd_add(&ipc, ULOOP_READ))
		return 1;
	send_command((struct command){.op = REGISTERED});
	uloop_run();
	return 0;
}
#endif
