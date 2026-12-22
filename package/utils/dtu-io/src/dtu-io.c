// SPDX-License-Identifier: GPL-2.0-only
/* One owner for terminal GPIOs and the internal ADC UART.
 * No flash access, arbitrary-pin API or arbitrary serial commands.
 */
#ifndef _DEFAULT_SOURCE
#define _DEFAULT_SOURCE
#endif
#include <errno.h>
#include <fcntl.h>
#include <linux/gpio.h>
#include <signal.h>
#include <stdbool.h>
#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/ioctl.h>
#include <sys/prctl.h>
#include <sys/socket.h>
#include <sys/vfs.h>
#include <sys/wait.h>
#include <time.h>
#include <termios.h>
#include <unistd.h>
#include <libubus.h>
#include <libubox/blobmsg.h>
#include <libubox/uloop.h>
#include <uci.h>
#include "debounce.h"
#include "ai-protocol.h"

#define INPUTS 4
#define OUTPUTS 7
#define LABEL_SIZE 97
#define CONFIG_TIMEOUT_MS 1500
#define TRANSPORT_TIMEOUT_MS 3000
#define RESTART_MS 500
#define GPIO_RETRY_MS 100
#define GPIO_RETRIES 3
#define AI_SAMPLE_MS 1000
#define AI_TIMEOUT_MS 1000
#define AI_FRESH_MS 5000
#define NOTIFY_LEASE_MS 30000

struct pin {
	const char *id, *name, *kind;
	unsigned int offset, terminal;
};

static const struct pin inputs[INPUTS] = {
	{"di0", "X0.0", "digital", 112, 26},
	{"di1", "X0.1", "digital", 138, 27},
	{"di2", "X0.2", "digital", 143, 28},
	{"di3", "X0.3", "digital", 144, 29},
};
static const struct pin outputs[OUTPUTS] = {
	{"do0", "Y0.0", "relay", 36, 17},
	{"do1", "Y0.1", "relay", 37, 18},
	{"do2", "Y0.2", "relay", 38, 19},
	{"do3", "Y1.0", "transistor", 117, 21},
	{"do4", "Y1.1", "transistor", 115, 22},
	{"do5", "Y1.2", "transistor", 114, 23},
	{"do6", "Y1.3", "transistor", 113, 24},
};

#include "transport.h"

struct channel_config {
	char label[LABEL_SIZE];
	bool inverted, startup, controllable;
	unsigned int debounce_ms;
};
struct configuration {
	struct channel_config di[INPUTS], dout[OUTPUTS];
};
static struct configuration config;
static struct input_state state[INPUTS];
static struct blob_buf reply;
static struct uloop_timeout debounce_timer, output_retry;
static unsigned int di_retries, do_retries;
static uint32_t di_seqno;
static struct uloop_fd di_port = {.fd = -1};
static struct uloop_timeout ai_timer, ai_deadline;
static struct uloop_fd ai_port = {.fd = -1};
static struct termios ai_saved_termios;
static struct ai_reply ai_pending, ai_values;
static bool ai_valid, ai_waiting;
static uint64_t ai_last_read;
static char ai_error[160];
static int do_fd = -1;
static bool supported, di_valid, do_valid, volatile_config;
static uint64_t do_bits;
static const char *config_directory;
static char hardware_error[160], di_error[160], do_error[160], config_error[160];

static struct uloop_process transport, reader;
static struct uloop_fd channel = {.fd = -1};
static struct uloop_timeout transport_timeout, restart, config_timeout, lease;
static int config_fd = -1, reload_slot = -1;
static bool initialized, configured, subscribed, notice_pending, changed;
static unsigned int deliveries;
static bool receiving, timed_out;
static int exit_code;

static void close_channel(void)
{
	uloop_timeout_cancel(&transport_timeout);
	uloop_timeout_cancel(&lease);
	if (channel.fd >= 0) {
		uloop_fd_delete(&channel);
		close(channel.fd);
		channel.fd = -1;
	}
	/* A deferred request belongs to the old connection only. */
	reload_slot = -1;
	subscribed = notice_pending = changed = receiving = false;
	deliveries = 0;
}

static void stop_transport(struct uloop_timeout *timer)
{
	(void)timer;
	close_channel();
	if (transport.pending)
		kill(transport.pid, SIGKILL);
}

static void supervise_transport(void)
{
	if (!receiving && !deliveries)
		uloop_timeout_cancel(&transport_timeout);
	else if (!transport_timeout.pending)
		uloop_timeout_set(&transport_timeout, TRANSPORT_TIMEOUT_MS);
}

static void respond(unsigned int slot, int status, struct blob_attr *data)
{
	struct response header = {.slot = slot, .status = status};
	size_t size = data ? blob_raw_len(data) : 0;
	struct iovec parts[] = {{&header, sizeof(header)}, {data, size}};
	struct msghdr msg = {.msg_iov = parts, .msg_iovlen = data ? 2 : 1};
	if (sendmsg(channel.fd, &msg, MSG_DONTWAIT | MSG_NOSIGNAL) !=
	    (ssize_t)(sizeof(header) + size)) {
		stop_transport(NULL);
		return;
	}
	deliveries++;
	supervise_transport();
}

/* Only one invalidation in flight. Coalesce subsequent transitions until
 * the transport confirms delivery, never waiting for socket space here. */
static void queue_notification(bool change)
{
	if (!subscribed)
		return;
	changed |= change;
	if (notice_pending)
		return;
	notice_pending = true;
	uloop_timeout_cancel(&lease);
	respond(NOTICE_SLOT, changed, NULL);
	changed = false;
}

static void renew_lease(struct uloop_timeout *timer)
{
	(void)timer;
	queue_notification(false);
}

static uint64_t monotonic_ms(void)
{
	struct timespec time;
	clock_gettime(CLOCK_MONOTONIC, &time);
	return (uint64_t)time.tv_sec * 1000 + time.tv_nsec / 1000000;
}

static void ai_close(void)
{
	if (ai_port.fd < 0)
		return;
	uloop_fd_delete(&ai_port);
	(void)tcsetattr(ai_port.fd, TCSANOW, &ai_saved_termios);
	(void)ioctl(ai_port.fd, TIOCNXCL);
	close(ai_port.fd);
	ai_port.fd = -1;
}

static void ai_failure(const char *reason)
{
	if (ai_valid)
		queue_notification(true);
	ai_waiting = ai_valid = false;
	snprintf(ai_error, sizeof(ai_error), "%s", reason);
	uloop_timeout_cancel(&ai_deadline);
}

static void ai_received(struct uloop_fd *port, unsigned int events)
{
	(void)events;
	char data[256];
	ssize_t count;
	if (port->error || port->eof) {
		ai_failure("AI serial device disconnected");
		ai_close();
		return;
	}
	/* Level-triggered: leave any further bytes for the next dispatch so a
	 * noisy UART cannot starve deadlines or GPIO interrupts. */
	if ((count = read(port->fd, data, sizeof(data))) > 0) {
		if (!ai_waiting)
			return;
		ai_feed(&ai_pending, data, count);
		if (ai_pending.failed) {
			ai_failure("Invalid AI response");
			return;
		}
		if (ai_complete(&ai_pending)) {
			const uint64_t now = monotonic_ms();
			if (!ai_valid || now - ai_last_read >= AI_FRESH_MS ||
			    memcmp(ai_values.current, ai_pending.current, sizeof(ai_values.current)))
				queue_notification(true);
			ai_values = ai_pending;
			ai_last_read = now;
			ai_valid = true;
			ai_waiting = false;
			ai_error[0] = 0;
			uloop_timeout_cancel(&ai_deadline);
		}
	}
	if (count < 0 && errno != EAGAIN && errno != EINTR) {
		ai_failure("Cannot read AI serial device");
		ai_close();
	}
}

static bool ai_open(void)
{
	int fd = open("/dev/ttyS4", O_RDWR | O_NOCTTY | O_NONBLOCK | O_CLOEXEC);
	struct termios raw;
	if (fd < 0)
		goto fail;
	if (tcgetattr(fd, &ai_saved_termios) || ioctl(fd, TIOCEXCL)) {
		close(fd);
		goto fail;
	}
	ai_port.fd = fd;
	raw = ai_saved_termios;
	cfmakeraw(&raw);
	raw.c_cflag &= ~(CRTSCTS | HUPCL);
	raw.c_cflag |= CLOCAL | CREAD;
	cfsetispeed(&raw, B9600);
	cfsetospeed(&raw, B9600);
	ai_port.cb = ai_received;
	if (tcsetattr(fd, TCSANOW, &raw) || uloop_fd_add(&ai_port, ULOOP_READ)) {
		ai_close();
		goto fail;
	}
	return true;
fail:
	ai_failure("AI serial device unavailable or busy");
	return false;
}

static void ai_timeout(struct uloop_timeout *timer)
{
	(void)timer;
	ai_failure("AI response timeout");
}

static void ai_query(struct uloop_timeout *timer)
{
	const char command[] = "AT+AIREAD\r\n";
	uloop_timeout_set(timer, AI_SAMPLE_MS);
	if (!supported || hardware_error[0])
		return;
	/* The query tick and response deadline can become ready together.
	 * Never flush an in-flight reply or replace its parser/deadline. If the
	 * query runs first, skip this tick and let the deadline finish it. */
	if (ai_waiting)
		return;
	if (ai_port.fd < 0 && !ai_open())
		return;
	memset(&ai_pending, 0, sizeof(ai_pending));
	if (tcflush(ai_port.fd, TCIFLUSH) ||
	    write(ai_port.fd, command, sizeof(command) - 1) != (ssize_t)sizeof(command) - 1) {
		ai_failure("Cannot query AI serial device");
		ai_close();
		return;
	}
	ai_waiting = true;
	uloop_timeout_set(&ai_deadline, AI_TIMEOUT_MS);
}

static void defaults(struct configuration *next)
{
	memset(next, 0, sizeof(*next));
	for (unsigned int i = 0; i < INPUTS; i++) {
		snprintf(next->di[i].label, LABEL_SIZE, "%s", inputs[i].name);
		/* Factory auto_test/get_di.sh: GPIO low = input active. */
		next->di[i].inverted = true;
		next->di[i].debounce_ms = 20;
	}
	for (unsigned int i = 0; i < OUTPUTS; i++) {
		snprintf(next->dout[i].label, LABEL_SIZE, "%s", outputs[i].name);
		next->dout[i].controllable = true;
	}
}

static bool number_option(struct uci_context *ctx, struct uci_section *section,
			  const char *name, unsigned int limit, unsigned int *value)
{
	const char *text = uci_lookup_option_string(ctx, section, name);
	struct uci_option *option = uci_lookup_option(ctx, section, name);
	char *end;
	unsigned long number;
	if (option && option->type != UCI_TYPE_STRING)
		return false;
	if (!text)
		return true;
	if (!*text || strspn(text, "0123456789") != strlen(text))
		return false;
	errno = 0;
	number = strtoul(text, &end, 10);
	if (errno || *end || number > limit)
		return false;
	*value = number;
	return true;
}

static bool channel_options(struct uci_context *ctx, struct uci_section *section,
			    struct channel_config *item, bool output)
{
	const char *label = uci_lookup_option_string(ctx, section, "label");
	struct uci_option *label_option = uci_lookup_option(ctx, section, "label");
	unsigned int a = output ? item->startup : item->inverted;
	unsigned int b = output ? item->controllable : item->debounce_ms;
	if (label_option && label_option->type != UCI_TYPE_STRING)
		return false;
	if (label) {
		if (!*label || strlen(label) >= LABEL_SIZE)
			return false;
		for (const unsigned char *p = (const unsigned char *)label; *p; p++)
			if (*p < 32 || *p == 127)
				return false;
		snprintf(item->label, LABEL_SIZE, "%s", label);
	}
	if (!number_option(ctx, section, output ? "startup" : "inverted", 1, &a) ||
	    !number_option(ctx, section, output ? "controllable" : "debounce_ms",
			   output ? 1 : 1000, &b))
		return false;
	if (output) {
		item->startup = a;
		item->controllable = b;
	} else {
		item->inverted = a;
		item->debounce_ms = b;
	}
	return true;
}

static bool load_config(struct configuration *next)
{
	struct uci_context *ctx = uci_alloc_context();
	struct uci_package *package = NULL;
	struct uci_element *element;
	bool ok = false;
	defaults(next);
	if (!ctx) {
		snprintf(config_error, sizeof(config_error), "Cannot allocate UCI context");
		return false;
	}
	if (config_directory)
		uci_set_confdir(ctx, config_directory);
	if (uci_load(ctx, "dtu_io", &package) != UCI_OK) {
		snprintf(config_error, sizeof(config_error), "Cannot read dtu_io configuration");
		goto out;
	}
	uci_foreach_element(&package->sections, element) {
		struct uci_section *section = uci_to_section(element);
		for (unsigned int i = 0; i < INPUTS + OUTPUTS; i++) {
			bool output = i >= INPUTS;
			unsigned int n = output ? i - INPUTS : i;
			const struct pin *pin = output ? &outputs[n] : &inputs[n];
			if (strcmp(element->name, pin->id))
				continue;
			if (strcmp(section->type, output ? "output" : "input") ||
			    !channel_options(ctx, section,
				output ? &next->dout[n] : &next->di[n], output)) {
				snprintf(config_error, sizeof(config_error), "Invalid configuration: %s", pin->id);
				goto out;
			}
		}
	}
	config_error[0] = 0;
	ok = true;
out:
	uci_free_context(ctx);
	return ok;
}

static bool read_board(void)
{
	char name[80];
	FILE *file = fopen("/tmp/sysinfo/board_name", "r");
	if (!file)
		return false;
	bool ok = fgets(name, sizeof(name), file) != NULL;
	fclose(file);
	if (!ok)
		return false;
	name[strcspn(name, "\r\n")] = 0;
	return !strcmp(name, "ebyte,ecm30");
}

static int request_lines(int chip, const struct pin *pins, unsigned int count,
			 bool output)
{
	struct gpio_v2_line_request request = {0};
	request.num_lines = count;
	request.config.flags = output ? GPIO_V2_LINE_FLAG_OUTPUT :
		(GPIO_V2_LINE_FLAG_INPUT | GPIO_V2_LINE_FLAG_EDGE_RISING |
		 GPIO_V2_LINE_FLAG_EDGE_FALLING);
	snprintf(request.consumer, sizeof(request.consumer), "dtu-io");
	for (unsigned int i = 0; i < count; i++)
		request.offsets[i] = pins[i].offset;
	if (output) {
		/* Apply all startup levels in the initial request, without a low glitch. */
		request.config.num_attrs = 1;
		request.config.attrs[0].attr.id = GPIO_V2_LINE_ATTR_ID_OUTPUT_VALUES;
		request.config.attrs[0].mask = (UINT64_C(1) << count) - 1;
		for (unsigned int i = 0; i < count; i++)
			if (config.dout[i].startup)
				request.config.attrs[0].attr.values |= UINT64_C(1) << i;
	}
	if (ioctl(chip, GPIO_V2_GET_LINE_IOCTL, &request) < 0)
		return -1;
	return request.fd;
}

static void hardware_init(void)
{
	struct gpiochip_info info = {0};
	int chip;
	if (!supported) {
		snprintf(hardware_error, sizeof(hardware_error), "No verified I/O profile for this board");
		return;
	}
	chip = open("/dev/gpiochip0", O_RDONLY | O_NONBLOCK | O_CLOEXEC);
	if (chip < 0 || ioctl(chip, GPIO_GET_CHIPINFO_IOCTL, &info) < 0) {
		snprintf(hardware_error, sizeof(hardware_error), "GPIO controller: %s", strerror(errno));
		goto out;
	}
	if (strcmp(info.label, "2000000.pinctrl") || info.lines != 224) {
		snprintf(hardware_error, sizeof(hardware_error), "GPIO controller does not match ECM30");
		goto out;
	}
	/* Validate every terminal before claiming any. Never touch UART DE or watchdog. */
	for (unsigned int i = 0; i < INPUTS + OUTPUTS; i++) {
		const struct pin *pin = i < INPUTS ? &inputs[i] : &outputs[i - INPUTS];
		struct gpio_v2_line_info line = {.offset = pin->offset};
		if (ioctl(chip, GPIO_V2_GET_LINEINFO_IOCTL, &line) < 0 || strcmp(line.name, pin->name)) {
			snprintf(hardware_error, sizeof(hardware_error), "GPIO identity mismatch: %s", pin->name);
			goto out;
		}
	}
	di_port.fd = request_lines(chip, inputs, INPUTS, false);
	if (di_port.fd < 0 || fcntl(di_port.fd, F_SETFL, O_NONBLOCK) < 0 ||
	    uloop_fd_add(&di_port, ULOOP_READ)) {
		snprintf(di_error, sizeof(di_error), "Request DI: %s", strerror(errno));
		if (di_port.fd >= 0)
			close(di_port.fd);
		di_port.fd = -1;
	}
	do_fd = request_lines(chip, outputs, OUTPUTS, true);
	if (do_fd < 0)
		snprintf(do_error, sizeof(do_error), "Request DO: %s", strerror(errno));
out:
	if (chip >= 0)
		close(chip);
}

/* Only retry reads on already claimed lines. After a bounded burst, leave
 * persistent faults to the next status request or hardware event. */
static void retry_gpio(struct uloop_timeout *timer, unsigned int *attempts)
{
	if (!timer->pending && *attempts < GPIO_RETRIES) {
		uloop_timeout_set(timer, GPIO_RETRY_MS << *attempts);
		(*attempts)++;
	}
}

static void inputs_lost(void)
{
	if (di_valid || di_port.fd < 0)
		uloop_timeout_cancel(&debounce_timer);
	if (di_valid)
		queue_notification(true);
	di_valid = false;
	if (di_port.fd >= 0)
		retry_gpio(&debounce_timer, &di_retries);
}

/* Consume a bounded batch of both-edge events and reconcile the entire
 * bank with the present levels, including any edges lost to FIFO overflow.
 * A bounce back to the same candidate still restarts its quiet period. */
static void refresh_inputs(void)
{
	if (di_port.fd < 0)
		return;
	struct gpio_v2_line_event edges[16 * INPUTS];
	struct gpio_v2_line_values di = {.mask = (1U << INPUTS) - 1};
	ssize_t n = read(di_port.fd, edges, sizeof(edges));
	if (!n || (n < 0 && errno != EAGAIN && errno != EINTR) || di_port.error || di_port.eof) {
		snprintf(di_error, sizeof(di_error), "DI event stream disconnected");
		uloop_fd_delete(&di_port);
		close(di_port.fd);
		di_port.fd = -1;
		inputs_lost();
		return;
	}
	bool restart_quiet = !di_valid || (n < 0 && errno == EINTR);
	/* The FIFO is shared. Missing records could include a bounce on
	 * any line, even if all surviving edges belong to another input.
	 * Account for consumed events even when the following GET fails. */
	for (ssize_t j = 0; j < n / (ssize_t)sizeof(*edges); j++) {
		if (edges[j].seqno != di_seqno + 1U)
			restart_quiet = true;
		di_seqno = edges[j].seqno;
	}
	if (ioctl(di_port.fd, GPIO_V2_LINE_GET_VALUES_IOCTL, &di) < 0) {
		snprintf(di_error, sizeof(di_error), "Read DI: %s", strerror(errno));
		inputs_lost();
		return;
	}
	uint64_t now = monotonic_ms(), due = UINT64_MAX;
	bool notify = !di_valid;
	di_valid = true;
	di_retries = 0;
	di_error[0] = 0;
	for (unsigned int i = 0; i < INPUTS; i++) {
		struct input_state *item = &state[i];
		bool stable = item->stable;
		/* Retain the last stable interpretation through a read fault,
		 * but count no time without reliable observations as quiet. */
		if (restart_quiet) {
			item->since = now;
		} else {
			for (ssize_t j = 0; j < n / (ssize_t)sizeof(*edges); j++)
				if (edges[j].offset == inputs[i].offset) {
					item->since = now;
					break;
				}
		}
		input_sample(item, !!(di.bits & (UINT64_C(1) << i)),
			     config.di[i].inverted, config.di[i].debounce_ms, now);
		notify |= stable != item->stable;
		uint64_t deadline = item->since + config.di[i].debounce_ms;
		if (item->stable != item->candidate && deadline < due)
			due = deadline;
	}
	uloop_timeout_cancel(&debounce_timer);
	/* uloop compares truncated millisecond differences; round up so a
	 * fractional tick cannot commit before the configured quiet interval. */
	if (due != UINT64_MAX)
		uloop_timeout_set(&debounce_timer, (int)(due - now) + 1);
	if (notify)
		queue_notification(true);
}

static void input_edge(struct uloop_fd *fd, unsigned int events)
{
	(void)fd; (void)events;
	refresh_inputs();
}

static void settle(struct uloop_timeout *timer)
{
	(void)timer;
	refresh_inputs();
}

static void outputs_lost(void)
{
	if (do_valid)
		queue_notification(true);
	do_valid = false;
	retry_gpio(&output_retry, &do_retries);
}

/* Only the immediate readback validates a command. Recovery reports the
 * actual bank, never replays the command or reapplies startup levels. */
static bool read_outputs(uint64_t mask, uint64_t expected)
{
	struct gpio_v2_line_values values = {.mask = (1U << OUTPUTS) - 1};
	if (ioctl(do_fd, GPIO_V2_LINE_GET_VALUES_IOCTL, &values) < 0 ||
	    (values.bits & mask) != expected) {
		snprintf(do_error, sizeof(do_error), "DO readback failed");
		outputs_lost();
		return false;
	}
	uloop_timeout_cancel(&output_retry);
	do_retries = 0;
	if (!do_valid || do_bits != values.bits)
		queue_notification(true);
	do_valid = true;
	do_bits = values.bits;
	do_error[0] = 0;
	return true;
}

static void recover_outputs(struct uloop_timeout *timer)
{
	(void)timer;
	read_outputs(0, 0);
}

static void pin_metadata(const struct pin *pin, const struct channel_config *item,
			 bool valid, const char *error)
{
	blobmsg_add_string(&reply, "id", pin->id);
	blobmsg_add_string(&reply, "name", pin->name);
	blobmsg_add_string(&reply, "kind", pin->kind);
	blobmsg_add_string(&reply, "label", item->label);
	blobmsg_add_u32(&reply, "terminal", pin->terminal);
	blobmsg_add_u8(&reply, "available", valid);
	if (!valid)
		blobmsg_add_string(&reply, "error", hardware_error[0] ? hardware_error : error);
}

static void build_status(void)
{
	void *array, *item;
	blob_buf_init(&reply, 0);
	blobmsg_add_string(&reply, "board", supported ? "ECM30" : "unknown");
	blobmsg_add_string(&reply, "version", "1.0.0");
	blobmsg_add_u8(&reply, "supported", supported);
	blobmsg_add_u8(&reply, "change_notifications", true);
	blobmsg_add_u32(&reply, "sample_ms", 0); /* edge-triggered digital inputs */
	blobmsg_add_u32(&reply, "ai_sample_ms", AI_SAMPLE_MS);
	blobmsg_add_string(&reply, "error", hardware_error);
	blobmsg_add_string(&reply, "config_error", config_error);
	blobmsg_add_u8(&reply, "volatile_config", volatile_config); /* tmpfs or ramfs */
	array = blobmsg_open_array(&reply, "di");
	for (unsigned int i = 0; supported && i < INPUTS; i++) {
		item = blobmsg_open_table(&reply, NULL);
		pin_metadata(&inputs[i], &config.di[i], di_valid, di_error);
		blobmsg_add_u8(&reply, "inverted", config.di[i].inverted);
		blobmsg_add_u32(&reply, "debounce_ms", config.di[i].debounce_ms);
		if (di_valid) {
			blobmsg_add_u8(&reply, "raw", state[i].raw);
			blobmsg_add_u8(&reply, "value", state[i].stable);
		}
		blobmsg_close_table(&reply, item);
	}
	blobmsg_close_array(&reply, array);
	array = blobmsg_open_array(&reply, "do");
	for (unsigned int i = 0; supported && i < OUTPUTS; i++) {
		item = blobmsg_open_table(&reply, NULL);
		pin_metadata(&outputs[i], &config.dout[i], do_valid, do_error);
		blobmsg_add_u8(&reply, "startup", config.dout[i].startup);
		blobmsg_add_u8(&reply, "controllable", config.dout[i].controllable);
		if (do_valid)
			blobmsg_add_u8(&reply, "value", !!(do_bits & (UINT64_C(1) << i)));
		blobmsg_close_table(&reply, item);
	}
	blobmsg_close_array(&reply, array);
	array = blobmsg_open_array(&reply, "ai");
	const uint64_t age = monotonic_ms() - ai_last_read;
	for (unsigned int i = 0; supported && i < 4; i++) {
		char id[8];
		snprintf(id, sizeof(id), "AI%u", i);
		item = blobmsg_open_table(&reply, NULL);
		blobmsg_add_string(&reply, "name", id);
		blobmsg_add_u32(&reply, "terminal", 11 + i);
		bool fresh = ai_valid && age < AI_FRESH_MS;
		blobmsg_add_string(&reply, "range", "4-20 mA");
		blobmsg_add_string(&reply, "unit", "uA");
		blobmsg_add_u8(&reply, "available", fresh);
		if (fresh) {
			/* Factory mapping AI0->ch4, AI1->ch3, AI2->ch2, AI3->ch1.
			 * cur_val is integer microamps; the LuCI view formats it as mA. */
			blobmsg_add_string(&reply, "value", ai_values.current[3 - i]);
			blobmsg_add_string(&reply, "original", ai_values.original[3 - i]);
			blobmsg_add_u32(&reply, "age_ms", age);
		} else {
			blobmsg_add_string(&reply, "error", ai_error[0] ? ai_error : "Waiting for AI response");
		}
		blobmsg_close_table(&reply, item);
	}
	blobmsg_close_array(&reply, array);
	array = blobmsg_open_array(&reply, "ao");
	blobmsg_close_array(&reply, array);
}

static int set_output(unsigned int index, bool value)
{
	struct gpio_v2_line_values values = {0};
	if (index >= OUTPUTS)
		return UBUS_STATUS_INVALID_ARGUMENT;
	if (!supported || do_fd < 0 || config_error[0])
		return UBUS_STATUS_NOT_SUPPORTED;
	if (!config.dout[index].controllable)
		return UBUS_STATUS_PERMISSION_DENIED;
	values.mask = UINT64_C(1) << index;
	values.bits = value ? values.mask : 0;
	if (ioctl(do_fd, GPIO_V2_LINE_SET_VALUES_IOCTL, &values) < 0) {
		snprintf(do_error, sizeof(do_error), "Write DO: %s", strerror(errno));
		outputs_lost();
		return UBUS_STATUS_UNKNOWN_ERROR;
	}
	if (!read_outputs(values.mask, values.bits))
		return UBUS_STATUS_UNKNOWN_ERROR;
	blob_buf_init(&reply, 0);
	blobmsg_add_u8(&reply, "value", value);
	return UBUS_STATUS_OK;
}

/* Start with a fresh uloop in the transport, and shed every hardware and
 * supervisor descriptor before either helper can enter a blocking library. */
static int launch(struct uloop_process *process, const char *mode)
{
	int pair[2];
	if (socketpair(AF_UNIX, SOCK_SEQPACKET | SOCK_CLOEXEC | SOCK_NONBLOCK, 0, pair))
		return -1;
	const pid_t parent = getpid();
	process->pid = fork();
	if (process->pid == 0) {
		if (prctl(PR_SET_PDEATHSIG, SIGKILL) || getppid() != parent ||
		    dup2(pair[1], WORKER_FD) < 0 || fcntl(WORKER_FD, F_SETFD, 0) < 0)
			_exit(1);
		execl("/proc/self/exe", "dtu-io", mode, config_directory, (char *)NULL);
		_exit(1);
	}
	close(pair[1]);
	if (process->pid < 0) {
		close(pair[0]);
		return -1;
	}
	uloop_process_add(process);
	return pair[0];
}

static void start_transport(struct uloop_timeout *timer)
{
	(void)timer;
	channel.fd = launch(&transport, "--transport");
	if (channel.fd < 0)
		uloop_timeout_set(&restart, RESTART_MS);
	else if (uloop_fd_add(&channel, ULOOP_READ))
		stop_transport(NULL);
	else
		uloop_timeout_set(&transport_timeout, TRANSPORT_TIMEOUT_MS);
}

static void transport_exited(struct uloop_process *p, int status)
{
	(void)p; (void)status;
	close_channel();
	uloop_timeout_set(&restart, RESTART_MS);
}

struct settings {
	struct configuration channels;
	char error[sizeof(config_error)];
	bool supported, volatile_config;
};

static int read_settings(void)
{
	struct settings next = {0};
	struct statfs fs;
	if (!load_config(&next.channels))
		memcpy(next.error, config_error, sizeof(next.error));
	next.supported = read_board();
	next.volatile_config = !statfs(config_directory ? config_directory : "/etc/config", &fs) &&
		(fs.f_type == 0x01021994 || (unsigned long)fs.f_type == 0x858458f6);
	return send(WORKER_FD, &next, sizeof(next), MSG_DONTWAIT | MSG_NOSIGNAL) != sizeof(next);
}

static void settings_failed(int status, const char *reason)
{
	if (!configured) {
		/* Never apply output defaults when startup configuration failed. */
		exit_code = 1;
		uloop_end();
		return;
	}
	bool was_valid = !config_error[0];
	snprintf(config_error, sizeof(config_error), "%s", reason);
	if (was_valid)
		queue_notification(true);
	if (reload_slot >= 0)
		respond(reload_slot, status, NULL);
	reload_slot = -1;
}

static void reader_timeout(struct uloop_timeout *timer)
{
	(void)timer;
	timed_out = true;
	kill(reader.pid, SIGKILL);
	/* Bound the caller independently of reaping. Leave the reader slot
	 * occupied until SIGCHLD; a late result must never be installed. */
	settings_failed(UBUS_STATUS_TIMEOUT, "Configuration timeout");
}

static bool start_reader(void)
{
	config_fd = launch(&reader, "--config");
	if (config_fd < 0)
		return false;
	timed_out = false;
	uloop_timeout_set(&config_timeout, CONFIG_TIMEOUT_MS);
	return true;
}

static void settings_ready(struct uloop_process *p, int status)
{
	(void)p;
	struct settings next;
	uloop_timeout_cancel(&config_timeout);
	bool complete = !timed_out && WIFEXITED(status) && !WEXITSTATUS(status) &&
		recv(config_fd, &next, sizeof(next), MSG_DONTWAIT | MSG_TRUNC) == sizeof(next);
	close(config_fd);
	config_fd = -1;
	if (timed_out)
		return;
	if (!complete || next.error[0]) {
		settings_failed(UBUS_STATUS_INVALID_ARGUMENT,
				complete ? next.error : "Configuration reader failed");
	} else {
		for (unsigned int i = 0; i < INPUTS; i++)
			if (config.di[i].inverted != next.channels.di[i].inverted ||
			    config.di[i].debounce_ms != next.channels.di[i].debounce_ms)
				state[i].valid = false;
		bool updated = config_error[0] || memcmp(&config, &next.channels, sizeof(config));
		config_error[0] = 0;
		config = next.channels;
		volatile_config = next.volatile_config;
		if (!configured) {
			configured = true;
			supported = next.supported;
			start_transport(NULL);
		} else {
			refresh_inputs();
			if (updated)
				queue_notification(true);
			if (reload_slot >= 0)
				respond(reload_slot, UBUS_STATUS_OK, NULL);
		}
	}
	reload_slot = -1;
}

static void receive_command(struct uloop_fd *fd, unsigned int events)
{
	(void)events;
	struct command cmd;
	ssize_t n = recv(fd->fd, &cmd, sizeof(cmd), MSG_TRUNC | MSG_DONTWAIT);
	if (n < 0 && (errno == EINTR || errno == EAGAIN))
		return;
	if (n != sizeof(cmd) || fd->eof || fd->error) {
		stop_transport(NULL);
		return;
	}
	switch (cmd.op) {
	case REGISTERED:
		uloop_timeout_cancel(&transport_timeout);
		/* Only the first successful registration can apply startup levels.
		 * Replacing a stalled bus endpoint must not touch the lines or UART. */
		if (!initialized) {
			initialized = true;
			hardware_init();
			refresh_inputs();
			if (do_fd >= 0)
				read_outputs(0, 0);
			if (supported && !hardware_error[0])
				uloop_timeout_set(&ai_timer, 1);
		}
		break;
	case RECEIVING:
		receiving = true;
		supervise_transport();
		break;
	case RECEIVED:
		receiving = false;
		supervise_transport();
		break;
	case DELIVERED:
		deliveries--;
		uloop_timeout_cancel(&transport_timeout);
		supervise_transport();
		if (cmd.slot == NOTICE_SLOT) {
			notice_pending = false;
			if (changed)
				queue_notification(true);
			else if (subscribed)
				uloop_timeout_set(&lease, NOTIFY_LEASE_MS);
		}
		break;
	case SUBSCRIPTION:
		subscribed = cmd.value;
		if (subscribed)
			uloop_timeout_set(&lease, NOTIFY_LEASE_MS);
		else {
			changed = false;
			uloop_timeout_cancel(&lease);
		}
		break;
	case STATUS:
		if (!di_valid && di_port.fd >= 0 && !debounce_timer.pending)
			refresh_inputs();
		if (!do_valid && do_fd >= 0 && !output_retry.pending)
			read_outputs(0, 0);
		if (channel.fd < 0)
			break;
		build_status();
		respond(cmd.slot, UBUS_STATUS_OK, reply.head);
		break;
	case SET_OUTPUT: {
		int status = set_output(cmd.index, cmd.value);
		if (channel.fd >= 0)
			respond(cmd.slot, status, status == UBUS_STATUS_OK ? reply.head : NULL);
		break;
	}
	case RELOAD:
		if (reader.pending) {
			respond(cmd.slot, UBUS_STATUS_SYSTEM_ERROR, NULL);
			break;
		}
		reload_slot = cmd.slot;
		if (!start_reader())
			settings_failed(UBUS_STATUS_SYSTEM_ERROR, "Cannot start configuration reader");
		break;
	}
}

int main(int argc, char **argv)
{
	if (argc == 2 || argc == 3) {
		if (!strcmp(argv[1], "--transport"))
			return run_transport();
		if (!strcmp(argv[1], "--config")) {
			config_directory = argv[2];
			return read_settings();
		}
	}
	if (argc == 3 && !strcmp(argv[1], "-c"))
		config_directory = argv[2];
	else if (argc != 1) {
		fprintf(stderr, "Usage: dtu-io [-c config-directory]\n");
		return 2;
	}
	if (uloop_init())
		return 1;
	transport.cb = transport_exited;
	transport_timeout.cb = stop_transport;
	restart.cb = start_transport;
	channel.cb = receive_command;
	reader.cb = settings_ready;
	config_timeout.cb = reader_timeout;
	lease.cb = renew_lease;
	di_port.cb = input_edge;
	debounce_timer.cb = settle;
	output_retry.cb = recover_outputs;
	ai_timer.cb = ai_query;
	ai_deadline.cb = ai_timeout;
	if (start_reader())
		uloop_run();
	else
		exit_code = 1;
	stop_transport(NULL);
	if (reader.pending)
		kill(reader.pid, SIGKILL);
	if (config_fd >= 0)
		close(config_fd);
	uloop_timeout_cancel(&debounce_timer);
	uloop_timeout_cancel(&output_retry);
	uloop_timeout_cancel(&ai_timer);
	uloop_timeout_cancel(&ai_deadline);
	ai_close();
	if (do_fd >= 0) {
		struct gpio_v2_line_values off = {.mask = (1U << OUTPUTS) - 1};
		if (ioctl(do_fd, GPIO_V2_LINE_SET_VALUES_IOCTL, &off) < 0)
			exit_code = 1;
		close(do_fd);
	}
	if (di_port.fd >= 0) {
		uloop_fd_delete(&di_port);
		close(di_port.fd);
	}
	blob_buf_free(&reply);
	uloop_done();
	return exit_code;
}
