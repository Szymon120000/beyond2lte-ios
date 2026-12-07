/* SPDX-License-Identifier: BSD-2-Clause
 * Unattended test plans (b2l_plan.h): read the plan the host left in the
 * USERDATA capture region, inject its touches and keys through the same HID
 * services the real digitizer and buttons use, save the frames being scanned
 * out, and record every step back into the region.
 *
 * A plan runs at most once: its sequence number is recorded before the first
 * step, so a plan that crashes the phone is not repeated on the next boot.
 * Every plan ends in a restart into recovery; the run limit and the hardware
 * watchdog (B2LPower.cpp) bring the phone back if the plan itself cannot.
 */
#include <IOKit/IOLib.h>
#include <kern/thread.h>
#include <kern/clock.h>
#include <sys/errno.h>
#include <pexpert/pexpert.h>
#include <pexpert/arm64/boot.h>
#include <arm64/b2l_diag.h>
#include "b2l_plan.h"

extern "C" {
int b2l_capture_io(int write, uint64_t off, void *buf, size_t count);
int b2l_capture_sync(void);
uint32_t b2l_fb_frames(void);
int b2l_fb_size(uint32_t *width, uint32_t *height);
int b2l_fb_capture(void *dst, size_t capacity, uint32_t *width, uint32_t *height, uint32_t *source);
void b2l_hid_touch_display(int finger, int down, int x, int y);
void b2l_hid_key(int key, int down);
void b2l_power_request_recovery(const char *why);
void b2l_plan_start(void);
size_t b2l_plan_command(const char *line, char *out, size_t cap);
size_t b2l_log_tail(char *out, size_t cap, size_t want);
size_t b2l_wifi_command(const char *line, char *out, size_t cap);
size_t b2l_flash_command(const char *line, char *out, size_t cap);
}

#define B2L_PLAN_FRAME_BYTES   (24u << 20)     /* 1440x3040 BGRA with room to spare */
#define B2L_PLAN_FB_WAIT_MS    600000u
#define B2L_PLAN_TAP_MS        80u
#define B2L_PLAN_SWIPE_STEP_MS 16u

static char *plan_text;
static struct b2l_plan *plan;
static struct b2l_results *res;
static uint8_t *frame;
static uint32_t width, height;
static uint64_t next_shot;

/*
 * Volume Down long-press captures (B2LInput.cpp calls the request below).
 * The ring and its header are described in b2l_plan.h. One request is kept
 * pending at a time: a hold during a capture is served after it, and further
 * holds collapse into that one.
 */
static uint8_t *manual_frame;
static struct b2l_manual_header *manual_header;
static int manual_active;
static uint32_t manual_request;

static uint32_t now_ms(void);

static void
manual_save(void)
{
	struct b2l_manual_slot rec;
	uint8_t invalid[64];
	uint64_t bytes = 0, base = 0;
	uint32_t w = 0, h = 0, source = 0, seq = 0, slot = 0;
	int error;

	memset(&rec, 0, sizeof(rec));
	memset(invalid, 0, sizeof(invalid));
	error = b2l_fb_capture(manual_frame, B2L_PLAN_FRAME_BYTES, &w, &h, &source);
	if (error) {
		goto drop;
	}
	bytes = (uint64_t)w * h * 4;
	if (bytes > B2L_CAP_MANUAL_SLOT_BYTES - B2L_CAP_MANUAL_DATA_OFF) {
		error = ENOSPC;
		goto drop;
	}
	seq = manual_header->count + 1;
	slot = manual_header->head % B2L_CAP_MANUAL_SLOTS;
	base = B2L_CAP_MANUAL_SLOT_OFF(slot);
	memcpy(rec.magic, B2L_MANUAL_SLOT_MAGIC, 8);
	rec.seq = seq;
	rec.bytes = (uint32_t)bytes;
	rec.width = w;
	rec.height = h;
	rec.stride = w * 4;
	rec.format = source;    /* BGRA; 1 from a flipped surface, 0 from the panel */
	rec.t_ms = now_ms();
	/* Invalidate the old record, write the pixels, then publish the record;
	 * the header is last, so an interrupted capture is never reported. */
	error = b2l_capture_io(1, base, invalid, sizeof(invalid));
	if (!error) error = b2l_capture_io(1, base + B2L_CAP_MANUAL_DATA_OFF, manual_frame, (size_t)bytes);
	if (!error) error = b2l_capture_io(1, base, &rec, sizeof(rec));
	if (error) {
		goto drop;
	}
	manual_header->count = seq;
	manual_header->head = (slot + 1) % B2L_CAP_MANUAL_SLOTS;
	manual_header->width = w;
	manual_header->height = h;
	manual_header->stride = rec.stride;
	manual_header->format = source;
	manual_header->last_seq = seq;
	manual_header->last_t_ms = rec.t_ms;
	error = b2l_capture_io(1, B2L_CAP_MANUAL_OFF, manual_header, sizeof(*manual_header));
	if (!error) {
		error = b2l_capture_sync();
	}
	if (error) {
		goto drop;
	}
	b2l_diag_record("B2L SHOT: saved seq=%u slot=%u %ux%u source=%u bytes=%u\n",
	    seq, slot, w, h, source, (unsigned)bytes);
	return;

drop:
	manual_header->dropped++;
	(void)b2l_capture_io(1, B2L_CAP_MANUAL_OFF, manual_header, sizeof(*manual_header));
	b2l_diag_record("B2L SHOT: capture failed error=%d; dropped=%u\n", error,
	    manual_header->dropped);
}

static void
manual_main(void *unused __unused, wait_result_t result __unused)
{
	if (b2l_capture_io(0, B2L_CAP_MANUAL_OFF, manual_header, sizeof(*manual_header))) {
		b2l_diag_record("B2L SHOT: header unreadable; manual capture disabled\n");
		goto out;
	}
	if (memcmp(manual_header->magic, B2L_MANUAL_HDR_MAGIC, 8) != 0 ||
	    manual_header->version != 1) {
		memset(manual_header, 0, sizeof(*manual_header));
		memcpy(manual_header->magic, B2L_MANUAL_HDR_MAGIC, 8);
		manual_header->version = 1;
		if (b2l_capture_io(1, B2L_CAP_MANUAL_OFF, manual_header, sizeof(*manual_header)) ||
		    b2l_capture_sync()) {
			b2l_diag_record("B2L SHOT: header unwritable; manual capture disabled\n");
			goto out;
		}
	}
	manual_frame = (uint8_t *)IOMallocData(B2L_PLAN_FRAME_BYTES);
	if (manual_frame == NULL) {
		b2l_diag_record("B2L SHOT: no frame buffer; manual capture disabled\n");
		goto out;
	}
	__atomic_store_n(&manual_active, 1, __ATOMIC_RELEASE);
	b2l_diag_record("B2L SHOT: ring ready slots=%u count=%u head=%u\n",
	    B2L_CAP_MANUAL_SLOTS, manual_header->count, manual_header->head);
	for (;;) {
		if (__atomic_load_n(&manual_request, __ATOMIC_ACQUIRE)) {
			__atomic_store_n(&manual_request, 0, __ATOMIC_RELEASE);
			manual_save();
		}
		IOSleep(50);
	}
out:
	thread_terminate(current_thread());
}

/* Called from the input poll on a long Volume Down hold. */
extern "C" int
b2l_manual_shot_request(void)
{
	if (!__atomic_load_n(&manual_active, __ATOMIC_ACQUIRE)) {
		return ENXIO;
	}
	__atomic_store_n(&manual_request, 1, __ATOMIC_RELEASE);
	return 0;
}

/*
 * Append " text" to the kernel boot arguments. The loader's copy is read-only
 * by now (writing it faulted on 0152), so the first append publishes a
 * writable copy that PE_boot_args() returns from then on (patch 0066). Later
 * appends write past the terminator first and turn the terminator into the
 * separating space last, so a concurrent parser sees the old or the complete
 * new string. PE_parse_boot_argn takes the first match: a key the loader
 * already set is not overridden, and arguments read earlier are unaffected.
 */
extern "C" char *b2l_boot_args_copy;
static char boot_args_copy[BOOT_LINE_LENGTH];

static bool
append_boot_arg(const char *text)
{
	char *args = __atomic_load_n(&b2l_boot_args_copy, __ATOMIC_ACQUIRE);
	size_t add = strlen(text);

	if (args == NULL) {
		strlcpy(boot_args_copy, PE_boot_args(), sizeof(boot_args_copy));
		args = boot_args_copy;
		__atomic_store_n(&b2l_boot_args_copy, args, __ATOMIC_RELEASE);
	}
	size_t len = strnlen(args, BOOT_LINE_LENGTH);
	if (len == 0 || len + 1 + add + 1 > BOOT_LINE_LENGTH) {
		return false;
	}
	memcpy(args + len + 1, text, add);
	args[len + 1 + add] = 0;
	__atomic_thread_fence(__ATOMIC_RELEASE);
	args[len] = ' ';
	return true;
}

static uint32_t
now_ms(void)
{
	uint64_t ns;

	absolutetime_to_nanoseconds(mach_absolute_time(), &ns);
	return (uint32_t)(ns / 1000000ull);
}

static int
save(void)
{
	res->h.updated_ms = now_ms();
	int error = b2l_capture_io(1, B2L_CAP_RES_OFF, res, sizeof(*res));
	return error ? error : b2l_capture_sync();
}

static void
touch(int down, int32_t x, int32_t y)
{
	b2l_hid_touch_display(0, down, b2l_plan_axis(x, width), b2l_plan_axis(y, height));
}

static int
wait_frames(uint32_t count, uint32_t timeout)
{
	uint32_t start = now_ms();

	while (b2l_fb_frames() < count) {
		if (now_ms() - start >= timeout) {
			return ETIMEDOUT;
		}
		IOSleep(50);
	}
	return 0;
}

static int
settle(uint32_t quiet, uint32_t timeout)
{
	uint32_t start = now_ms(), since = start, last = b2l_fb_frames();

	for (;;) {
		IOSleep(50);
		uint32_t t = now_ms(), f = b2l_fb_frames();
		if (f != last) {
			last = f;
			since = t;
		} else if (t - since >= quiet) {
			return 0;
		}
		if (t - start >= timeout) {
			return ETIMEDOUT;
		}
	}
}

static int
shot(const struct b2l_plan_step *s, uint32_t index)
{
	uint32_t w, h, source;

	if (res->h.shots >= B2L_PLAN_MAX_SHOTS) {
		return ENOSPC;
	}
	int error = b2l_fb_capture(frame, B2L_PLAN_FRAME_BYTES, &w, &h, &source);
	if (error) {
		return error;
	}
	uint64_t bytes = (uint64_t)w * h * 4;
	if (next_shot + bytes > B2L_CAP_PLAN_LIMIT) {
		return ENOSPC;
	}
	uint32_t frames = b2l_fb_frames(), t = now_ms();
	error = b2l_capture_io(1, next_shot, frame, (size_t)bytes);
	if (error) {
		return error;
	}
	struct b2l_res_shot *r = &res->shot[res->h.shots++];
	r->offset = next_shot;
	r->bytes = (uint32_t)bytes;
	r->width = w;
	r->height = h;
	r->stride = w * 4;
	r->format = source;     /* BGRA; 1 from a flipped surface, 0 from the panel */
	r->t_ms = t;
	r->step = index;
	r->swaps = frames;
	memcpy(r->name, s->name, sizeof(r->name));
	next_shot = (next_shot + bytes + B2L_CAP_SHOT_ALIGN - 1) / B2L_CAP_SHOT_ALIGN * B2L_CAP_SHOT_ALIGN;
	return 0;
}

static int
step(const struct b2l_plan_step *s, uint32_t index)
{
	switch (s->op) {
	case B2L_OP_SLEEP:
		IOSleep((unsigned)s->a[0]);
		return 0;
	case B2L_OP_FRAMES:
		return wait_frames((uint32_t)s->a[0], (uint32_t)s->a[1]);
	case B2L_OP_SETTLE:
		return settle((uint32_t)s->a[0], (uint32_t)s->a[1]);
	case B2L_OP_TAP:
	case B2L_OP_HOLD:
		touch(1, s->a[0], s->a[1]);
		IOSleep(s->op == B2L_OP_TAP ? B2L_PLAN_TAP_MS : (unsigned)s->a[2]);
		touch(0, s->a[0], s->a[1]);
		return 0;
	case B2L_OP_SWIPE: {
		uint32_t n = (uint32_t)s->a[4] / B2L_PLAN_SWIPE_STEP_MS;
		if (n < 2) n = 2;
		for (uint32_t i = 0; i <= n; i++) {
			int32_t x = s->a[0] + (int32_t)(((int64_t)(s->a[2] - s->a[0]) * i) / n);
			int32_t y = s->a[1] + (int32_t)(((int64_t)(s->a[3] - s->a[1]) * i) / n);
			touch(1, x, y);
			IOSleep(B2L_PLAN_SWIPE_STEP_MS);
		}
		touch(0, s->a[2], s->a[3]);
		return 0;
	}
	case B2L_OP_KEY:
		b2l_hid_key(s->a[0], 1);
		IOSleep((unsigned)s->a[1]);
		b2l_hid_key(s->a[0], 0);
		return 0;
	case B2L_OP_SHOT:
		return shot(s, index);
	case B2L_OP_RESTART:
	case B2L_OP_TRACE:
	case B2L_OP_BOOTARG:
		return 0;
	}
	return EINVAL;
}

static void
plan_main(void *unused __unused, wait_result_t result __unused)
{
	uint32_t line;

	if (b2l_capture_io(0, B2L_CAP_PLAN_OFF, plan_text, B2L_CAP_PLAN_BYTES) ||
	    memcmp(plan_text, "B2LPLAN1", 8) != 0) {
		b2l_diag_record("B2L PLAN: none in the capture region\n");
		goto out;
	}
	plan_text[B2L_CAP_PLAN_BYTES - 1] = 0;
	if (b2l_capture_io(0, B2L_CAP_RES_OFF, res, sizeof(*res))) {
		goto out;
	}
	line = b2l_plan_parse(plan_text, B2L_CAP_PLAN_BYTES, plan);
	if (line) {
		b2l_diag_record("B2L PLAN: malformed at line %u; not run\n", line);
		memset(res, 0, sizeof(*res));
		memcpy(res->h.magic, "B2LRES01", 8);
		res->h.version = 1;
		res->h.state = B2L_RES_FAILED;
		res->h.error_line = line;
		save();
		goto out;
	}
	if (memcmp(res->h.magic, "B2LRES01", 8) == 0 && res->h.seq == plan->seq) {
		b2l_diag_record("B2L PLAN: seq %u already ran (state %u); not repeated\n", plan->seq, res->h.state);
		goto out;
	}
	/* Traces cover the whole boot, so they apply on load, before any step. */
	for (uint32_t i = 0, t = 0; i < plan->count; i++) {
		if (plan->step[i].op == B2L_OP_TRACE) {
			b2l_trace_set(t++, plan->step[i].name);
			b2l_diag_record("B2L PLAN: tracing failing syscalls of %s\n", plan->step[i].name);
		} else if (plan->step[i].op == B2L_OP_BOOTARG) {
			bool ok = append_boot_arg(plan->step[i].name);
			b2l_diag_record("B2L PLAN: boot argument %s %s\n", plan->step[i].name, ok ? "appended" : "did not fit");
		}
	}
	memset(res, 0, sizeof(*res));
	memcpy(res->h.magic, "B2LRES01", 8);
	res->h.version = 1;
	res->h.seq = plan->seq;
	res->h.state = B2L_RES_RUNNING;
	res->h.started_ms = now_ms();
	if (save()) {
		b2l_diag_record("B2L PLAN: results unwritable; not run\n");
		goto out;
	}
	frame = (uint8_t *)IOMallocData(B2L_PLAN_FRAME_BYTES);
	if (frame == NULL) {
		b2l_diag_record("B2L PLAN: no frame buffer; not run\n");
		res->h.state = B2L_RES_FAILED;
		save();
		goto out;
	}
	b2l_diag_record("B2L PLAN: seq %u, %u steps, waiting for the first iOS frame\n", plan->seq, plan->count);
	for (uint32_t waited = 0; b2l_fb_size(&width, &height) != 0; waited += 500) {
		if (waited >= B2L_PLAN_FB_WAIT_MS) {
			b2l_diag_record("B2L PLAN: no iOS frame after %u s\n", B2L_PLAN_FB_WAIT_MS / 1000);
			res->h.state = B2L_RES_FAILED;
			save();
			b2l_power_request_recovery("test plan finished");
			goto out;
		}
		IOSleep(500);
	}
	res->h.width = width;
	res->h.height = height;
	next_shot = B2L_CAP_SHOT_OFF;
	for (uint32_t i = 0; i < plan->count; i++) {
		const struct b2l_plan_step *s = &plan->step[i];
		struct b2l_res_step *r = &res->step[i];
		r->step = i;
		r->op = s->op;
		r->line = s->line;
		r->start_ms = now_ms();
		r->swaps_before = b2l_fb_frames();
		r->status = step(s, i);
		r->end_ms = now_ms();
		r->swaps_after = b2l_fb_frames();
		res->h.steps = i + 1;
		if (s->op == B2L_OP_RESTART) {
			res->h.state = B2L_RES_DONE;
		}
		b2l_diag_record("B2L PLAN: step %u line %u op %u status %d %u ms frames %u->%u\n",
		    i, s->line, s->op, r->status, r->end_ms - r->start_ms, r->swaps_before, r->swaps_after);
		int error = save();
		if (error) {
			b2l_diag_record("B2L PLAN: results write failed error=%d; stopping\n", error);
			b2l_power_request_recovery("test plan finished");
			goto out;
		}
		if (s->op == B2L_OP_RESTART) {
			b2l_power_request_recovery("test plan finished");
			goto out;
		}
	}
out:
	if (frame != NULL) {
		IOFreeData(frame, B2L_PLAN_FRAME_BYTES);
		frame = NULL;
	}
	IOFreeData(plan_text, B2L_CAP_PLAN_BYTES);
	IOFreeData(plan, sizeof(*plan));
	IOFreeData(res, sizeof(*res));
	thread_terminate(current_thread());
}

extern "C" void
b2l_plan_start(void)
{
	thread_t thread;

	plan_text = (char *)IOMallocData(B2L_CAP_PLAN_BYTES);
	plan = (struct b2l_plan *)IOMallocZeroData(sizeof(*plan));
	res = (struct b2l_results *)IOMallocZeroData(sizeof(*res));
	if (plan_text == NULL || plan == NULL || res == NULL ||
	    kernel_thread_start(&plan_main, NULL, &thread) != KERN_SUCCESS) {
		b2l_diag_record("B2L PLAN: runner unavailable\n");
	} else {
		thread_deallocate(thread);
	}
	/* The manual-capture ring is independent of plans: holding Volume Down
	 * must save a frame even when the capture region holds no plan. */
	manual_header = (struct b2l_manual_header *)IOMallocData(sizeof(*manual_header));
	if (manual_header == NULL ||
	    kernel_thread_start(&manual_main, NULL, &thread) != KERN_SUCCESS) {
		b2l_diag_record("B2L SHOT: runner unavailable\n");
	} else {
		thread_deallocate(thread);
	}
}

/*
 * One shell command from ADB (B2LADB.cpp). Plan steps that drive the UI are
 * accepted as single lines: tap, hold, swipe, key, sleep, settle, frames.
 * Plus: help, uptime, log [BYTES]. Runs on the ADB thread; steps block it.
 */
static struct b2l_plan *command_plan;

extern "C" size_t
b2l_plan_command(const char *line, char *out, size_t cap)
{
	static const char help[] =
	    "commands: help | uptime | log [bytes] | tap X Y | hold X Y MS | swipe X1 Y1 X2 Y2 MS |\n"
	    "  key power|volup|voldown|home [MS] | sleep MS | settle QUIET TIMEOUT | frames N TIMEOUT\n"
	    "wifi [0-6] | wifi scan | join SSID [PASSPHRASE] | leave | status | netif | ip A/LEN GW [DNS] | ping IP | console (wifi help)\n"
	    "flashboot [SHA256 | drop]: the image sent with `adb exec-in bootimg < boot.img`, to the card's BOOT\n"
	    "adb reboot | adb reboot recovery restart the phone\n";
	int n;

	if (cap == 0) {
		return 0;
	}
	if (!strncmp(line, "help", 4)) {
		strlcpy(out, help, cap);
		return strlen(out);
	}
	if (!strcmp(line, "uptime")) {
		uint32_t w = 0, h = 0;
		b2l_fb_size(&w, &h);
		n = snprintf(out, cap, "uptime %u ms, frames %u, display %ux%u\n", now_ms(), b2l_fb_frames(), w, h);
		return n > 0 ? ((size_t)n < cap ? (size_t)n : cap - 1) : 0;
	}
	if (!strncmp(line, "log", 3) && (line[3] == 0 || line[3] == ' ')) {
		unsigned long want = 4000;
		if (line[3] == ' ') {
			want = 0;
			for (const char *c = line + 4; *c >= '0' && *c <= '9' && want < 100000000ul; c++) {
				want = want * 10 + (unsigned long)(*c - '0');
			}
		}
		return b2l_log_tail(out, cap, want ? want : 4000);
	}
	if (!strncmp(line, "wifi", 4) && (line[4] == 0 || line[4] == ' ')) {
		return b2l_wifi_command(line, out, cap);
	}
	if (!strncmp(line, "flashboot", 9) && (line[9] == 0 || line[9] == ' ')) {
		return b2l_flash_command(line, out, cap);
	}
	/* A plan step: reuse the parser, so the syntax is exactly the plan's. */
	char text[300];
	n = snprintf(text, sizeof(text), "B2LPLAN1 1\n%s\nrestart\n", line);
	if (n <= 0 || (size_t)n >= sizeof(text)) {
		n = snprintf(out, cap, "line too long\n");
		return n > 0 ? (size_t)n : 0;
	}
	if (command_plan == NULL) {
		command_plan = (struct b2l_plan *)IOMallocZeroData(sizeof(*command_plan));
		if (command_plan == NULL) {
			n = snprintf(out, cap, "no memory\n");
			return n > 0 ? (size_t)n : 0;
		}
	}
	if (b2l_plan_parse(text, (uint32_t)n, command_plan) || command_plan->count != 2) {
		n = snprintf(out, cap, "unknown command; try help\n");
		return n > 0 ? (size_t)n : 0;
	}
	const struct b2l_plan_step *st = &command_plan->step[0];
	if (st->op == B2L_OP_SHOT || st->op == B2L_OP_TRACE || st->op == B2L_OP_BOOTARG) {
		n = snprintf(out, cap, "only in test plans for now\n");
		return n > 0 ? (size_t)n : 0;
	}
	if (b2l_fb_size(&width, &height) != 0 &&
	    (st->op == B2L_OP_TAP || st->op == B2L_OP_HOLD || st->op == B2L_OP_SWIPE)) {
		n = snprintf(out, cap, "no iOS frame yet\n");
		return n > 0 ? (size_t)n : 0;
	}
	uint32_t f0 = b2l_fb_frames(), t0 = now_ms();
	int status = step(st, 0);
	n = snprintf(out, cap, "status %d, %u ms, frames %u->%u\n", status, now_ms() - t0, f0, b2l_fb_frames());
	return n > 0 ? ((size_t)n < cap ? (size_t)n : cap - 1) : 0;
}
