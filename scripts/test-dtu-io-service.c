// SPDX-License-Identifier: GPL-2.0-only
/* Native integration fixture for test-dtu-io-service.py. Replace only the
 * board, GPIO kernel boundary and device paths. Run real uloop, UCI and ubus
 * (including the service's exec'd helpers) against a private bus and PTY. */
#ifndef _GNU_SOURCE
#define _GNU_SOURCE
#endif
#include <assert.h>
#include <fcntl.h>
#include <linux/gpio.h>
#include <stdarg.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/ioctl.h>
#include <sys/socket.h>
#include <unistd.h>
#include <libubus.h>
#include <uci.h>

static int board_open(const char *path, int flags, ...);
static FILE *board_fopen(const char *path, const char *mode);
static int board_ioctl(int fd, unsigned long op, ...);
static ssize_t board_read(int fd, void *buffer, size_t size);
static int config_load(struct uci_context *ctx, const char *name, struct uci_package **p);
static struct ubus_context *private_bus(const char *path);
static int register_service(struct ubus_context *ctx, struct ubus_object *obj);
static int bus_reply(struct ubus_context *ctx, struct ubus_request_data *req, struct blob_attr *msg);

#define open board_open
#define fopen board_fopen
#define ioctl board_ioctl
#define read board_read
#define uci_load config_load
#define ubus_connect private_bus
#define ubus_add_object register_service
#define ubus_send_reply bus_reply
#include "../package/utils/dtu-io/src/dtu-io.c"
#undef open
#undef fopen
#undef ioctl
#undef read
#undef uci_load
#undef ubus_connect
#undef ubus_add_object
#undef ubus_send_reply

static uint64_t input_levels, output_levels;

static void event(char type)
{
	assert(dprintf(STDOUT_FILENO, "%c %ld\n", type, (long)getpid()) > 0);
}

static int board_open(const char *path, int flags, ...)
{
	assert(flags & O_NONBLOCK);
	if (!strcmp(path, "/dev/ttyS4"))
		return open("serial", flags);
	assert(!strcmp(path, "/dev/gpiochip0"));
	return open("/dev/null", flags);
}

static FILE *board_fopen(const char *path, const char *mode)
{
	assert(!strcmp(path, "/tmp/sysinfo/board_name"));
	return fopen("board", mode);
}

static int board_ioctl(int fd, unsigned long op, ...)
{
	if (op == TIOCEXCL || op == TIOCNXCL)
		return ioctl(fd, op);
	int result = 0;
	va_list args;
	va_start(args, op);
	if (op == GPIO_GET_CHIPINFO_IOCTL) {
		struct gpiochip_info *chip = va_arg(args, struct gpiochip_info *);
		strcpy(chip->label, "2000000.pinctrl");
		chip->lines = 224;
	} else if (op == GPIO_V2_GET_LINEINFO_IOCTL) {
		struct gpio_v2_line_info *line = va_arg(args, struct gpio_v2_line_info *);
		for (unsigned int i = 0; i < INPUTS + OUTPUTS; i++) {
			const struct pin *pin = i < INPUTS ? &inputs[i] : &outputs[i - INPUTS];
			if (pin->offset == line->offset)
				strcpy(line->name, pin->name);
		}
	} else if (op == GPIO_V2_GET_LINE_IOCTL) {
		struct gpio_v2_line_request *request = va_arg(args, struct gpio_v2_line_request *);
		if (request->config.flags & GPIO_V2_LINE_FLAG_INPUT) {
			assert(request->config.flags & GPIO_V2_LINE_FLAG_EDGE_RISING);
			assert(request->config.flags & GPIO_V2_LINE_FLAG_EDGE_FALLING);
			request->fd = open("edges", O_RDONLY | O_NONBLOCK | O_CLOEXEC);
		} else {
			request->fd = open("outputs", O_RDONLY | O_CLOEXEC);
			output_levels = request->config.attrs[0].attr.values;
			event('O');
		}
		assert(request->fd >= 0);
	} else {
		struct gpio_v2_line_values *values = va_arg(args, struct gpio_v2_line_values *);
		if (op == GPIO_V2_LINE_SET_VALUES_IOCTL) {
			assert(fd == do_fd);
			event('W');
			if (!unlink("fail-write")) {
				result = -1;
			} else if (unlink("ignore-write")) {
				output_levels = (output_levels & ~values->mask) | (values->bits & values->mask);
				if (!output_levels)
					event('Z');
			}
		} else {
			assert(op == GPIO_V2_LINE_GET_VALUES_IOCTL);
			values->bits = (fd == do_fd ? output_levels : input_levels) & values->mask;
			event(fd == do_fd ? 'D' : 'I');
			if (!unlink(fd == do_fd ? "fail-do-read" : "fail-di-read") ||
			    (fd == do_fd && !access("hold-do-read", F_OK)))
				result = -1;
		}
	}
	va_end(args);
	if (result)
		errno = EIO;
	return result;
}

static ssize_t board_read(int fd, void *buffer, size_t size)
{
	if (fd != di_port.fd) {
		ssize_t n = read(fd, buffer, size);
		if (n > 0)
			event('A');
		return n;
	}
	static uint32_t seqno;
	static bool overflow;
	struct gpio_v2_line_event *edge = buffer;
	assert(size >= 2 * sizeof(*edge));
	unsigned char level;
	ssize_t n = read(fd, &level, 1);
	if (n < 0 && errno == EAGAIN && overflow) {
		/* At DI0's settle deadline, two DI0 transitions have been
		 * evicted. Only DI2 edges survive; neither level has changed. */
		overflow = false;
		seqno += 2;
		edge[0] = (struct gpio_v2_line_event){.seqno = ++seqno, .offset = inputs[2].offset,
			.id = GPIO_V2_LINE_EVENT_RISING_EDGE};
		edge[1] = (struct gpio_v2_line_event){.seqno = ++seqno, .offset = inputs[2].offset,
			.id = GPIO_V2_LINE_EVENT_FALLING_EDGE};
		return 2 * sizeof(*edge);
	}
	if (n != 1)
		return n;
	overflow = level == 'G';
	unsigned int index = level == 'F' ? 1 : 0;
	*edge = (struct gpio_v2_line_event){.seqno = ++seqno, .offset = inputs[index].offset,
		.id = level ? GPIO_V2_LINE_EVENT_RISING_EDGE : GPIO_V2_LINE_EVENT_FALLING_EDGE};
	if (level)
		input_levels |= UINT64_C(1) << index;
	else
		input_levels &= ~(UINT64_C(1) << index);
	return sizeof(*edge);
}

static int config_load(struct uci_context *ctx, const char *name, struct uci_package **p)
{
	event('R');
	return uci_load(ctx, name, p);
}

static struct ubus_context *private_bus(const char *path)
{
	assert(!path);
	return ubus_connect(getenv("TEST_BUS"));
}

static void subscribe(struct ubus_context *ctx, struct ubus_object *obj)
{
	subscribers_changed(ctx, obj);
	if (obj->has_subscribers)
		event('S');
}

static int register_service(struct ubus_context *ctx, struct ubus_object *obj)
{
	obj->subscribe_cb = subscribe;
	int result = ubus_add_object(ctx, obj);
	if (!result)
		event('V');
	return result;
}

static int bus_reply(struct ubus_context *ctx, struct ubus_request_data *req, struct blob_attr *msg)
{
	if (unlink("stall"))
		return ubus_send_reply(ctx, req, msg);
	/* Wait for the test to suspend its private ubusd. Force the real library
	 * into its full-socket path with a valid reply larger than SO_SNDBUF. */
	int gate = open("gate", O_RDONLY | O_CLOEXEC);
	int capacity = 1024;
	assert(gate >= 0 && !setsockopt(ctx->sock.fd, SOL_SOCKET, SO_SNDBUF, &capacity, sizeof(capacity)));
	event('B');
	char byte;
	assert(read(gate, &byte, 1) == 1);
	close(gate);
	static const unsigned char data[16384];
	blob_buf_init(&reply, 0);
	blobmsg_add_field(&reply, BLOBMSG_TYPE_UNSPEC, "payload", data, sizeof(data));
	event('F');
	int result = ubus_send_reply(ctx, req, reply.head);
	event('E');
	return result;
}
