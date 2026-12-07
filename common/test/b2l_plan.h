/* SPDX-License-Identifier: BSD-2-Clause
 * Unattended test plans: the host writes a short text plan into the capture
 * region, XNU runs it (injected touches and keys, waits, screenshots) and
 * writes results and full-resolution frames back into the same region.
 * Free of kernel types so the host test runs it.
 *
 * The capture region is raw space in USERDATA after the HFS volume: no
 * filesystem and no journal, so a watchdog reset loses at most the step in
 * progress. Layout, offsets from the region start:
 *   0        64 KiB  plan text (host writes; kernel only reads)
 *   64 KiB   64 KiB  results: header, shot table, step table (kernel writes)
 *   1 MiB    ...     frames, each 1 MiB aligned, BGRA rows as scanned out
 *
 * Plan text: first line "B2LPLAN1 <seq>", then one step per line, '#' for
 * comments. Coordinates are pixels of the presented display (the area below
 * the camera band that iOS draws), times in milliseconds.
 *   sleep MS                  wait
 *   frames N TIMEOUT          wait until N frames were presented since boot
 *   settle QUIET TIMEOUT      wait until no frame was presented for QUIET
 *   tap X Y                   touch down and up
 *   hold X Y MS               touch down, wait, up
 *   swipe X1 Y1 X2 Y2 MS      drag in 16 ms steps
 *   key power|volup|voldown|home [MS]
 *   shot NAME                 save the frame being scanned out
 *   restart                   restart into recovery (ends the plan)
 *   trace NAME                log every failing syscall of processes with
 *                             this name (p_comm), from boot; applied when the
 *                             plan is loaded, wherever it appears; at most 4
 *   bootarg KEY=NUMBER        append to the kernel boot arguments when the
 *                             plan is loaded: only arguments read later, and
 *                             not already set by the loader, see it; at most 4
 */
#ifndef _B2L_PLAN_H
#define _B2L_PLAN_H

#include <stdint.h>

#define B2L_CAP_BYTES           (1ull << 30)
#define B2L_CAP_GAP             (1ull << 30)    /* kept free after the HFS volume */
#define B2L_CAP_PLAN_OFF        0u
#define B2L_CAP_PLAN_BYTES      65536u
#define B2L_CAP_RES_OFF         65536u
#define B2L_CAP_RES_BYTES       65536u
#define B2L_CAP_SHOT_OFF        (1u << 20)
#define B2L_CAP_SHOT_ALIGN      (1u << 20)

/*
 * Manual screenshots. Holding Volume Down saves the frame being scanned out,
 * independent of any plan. The ring below is a fixed part of the capture
 * region, so it survives reboots and a plan never writes into it: plan shots
 * are limited to B2L_CAP_PLAN_LIMIT. Each slot is 24 MiB: a 64-byte record
 * followed by the BGRA rows at +64 KiB, enough for the full panel.
 */
#define B2L_CAP_MANUAL_OFF      (512ull << 20)
#define B2L_CAP_MANUAL_BYTES    (512ull << 20)
#define B2L_CAP_PLAN_LIMIT      B2L_CAP_MANUAL_OFF
#define B2L_CAP_MANUAL_SLOTS    20u
#define B2L_CAP_MANUAL_SLOT_BYTES (24u << 20)
#define B2L_CAP_MANUAL_DATA_OFF 65536u
#define B2L_CAP_MANUAL_SLOT_OFF(n) \
	(B2L_CAP_MANUAL_OFF + 65536u + (uint64_t)(n) * B2L_CAP_MANUAL_SLOT_BYTES)

#define B2L_MANUAL_HDR_MAGIC    "B2LSHOTH"
#define B2L_MANUAL_SLOT_MAGIC   "B2LSHOT1"

/* Written after BGRA in the slot, then after the header; a reset mid-capture
 * leaves the old record or an invalid one, never a record for new data. */
struct b2l_manual_header {
	char magic[8];
	uint32_t version, count, head, dropped;
	uint32_t width, height, stride, format;
	uint32_t last_seq, last_t_ms;
	uint8_t reserved[256 - 48];
};
struct b2l_manual_slot {
	char magic[8];
	uint32_t seq, bytes, width, height, stride, format, t_ms;
	uint8_t reserved[64 - 36];
};
_Static_assert(sizeof(struct b2l_manual_header) == 256, "manual header");
_Static_assert(sizeof(struct b2l_manual_slot) == 64, "manual slot record");
_Static_assert(B2L_CAP_MANUAL_OFF + B2L_CAP_MANUAL_BYTES <= B2L_CAP_BYTES, "manual ring fits");
_Static_assert(65536u + (uint64_t)B2L_CAP_MANUAL_SLOTS * B2L_CAP_MANUAL_SLOT_BYTES <=
    B2L_CAP_MANUAL_BYTES, "manual slots fit");

#define B2L_PLAN_MAX_STEPS      256u
#define B2L_PLAN_MAX_SHOTS      60u
#define B2L_PLAN_NAME           16u     /* shot names, as stored in results */
#define B2L_PLAN_TEXT           32u     /* step text: names, traces, boot arguments */

enum b2l_plan_op {
	B2L_OP_NONE, B2L_OP_SLEEP, B2L_OP_FRAMES, B2L_OP_SETTLE, B2L_OP_TAP, B2L_OP_HOLD,
	B2L_OP_SWIPE, B2L_OP_KEY, B2L_OP_SHOT, B2L_OP_RESTART, B2L_OP_TRACE, B2L_OP_BOOTARG,
};
#define B2L_PLAN_MAX_TRACES     4u

/* Key numbers as b2l_hid_key: 0 power, 1 volume up, 2 volume down, 3 home. */
struct b2l_plan_step {
	uint32_t op;
	int32_t a[5];
	char name[B2L_PLAN_TEXT];
	uint32_t line;
};

struct b2l_plan {
	uint32_t seq, count, traces, bootargs;
	struct b2l_plan_step step[B2L_PLAN_MAX_STEPS];
};

/* Results, little endian as the CPU writes them. */
#define B2L_RES_RUNNING 1u
#define B2L_RES_DONE    2u
#define B2L_RES_FAILED  3u
struct b2l_res_header {
	char magic[8];                  /* "B2LRES01" */
	uint32_t version, seq, state, steps, shots, error_line;
	uint32_t width, height, started_ms, updated_ms;
	uint8_t reserved[256 - 48];
};
struct b2l_res_shot {
	uint64_t offset;
	uint32_t bytes, width, height, stride, format, t_ms, step, swaps;
	char name[B2L_PLAN_NAME];
	uint8_t reserved[64 - 56];
};
struct b2l_res_step {
	uint32_t step, op;
	int32_t status;
	uint32_t start_ms, end_ms, swaps_before, swaps_after, line;
};
struct b2l_results {
	struct b2l_res_header h;
	struct b2l_res_shot shot[B2L_PLAN_MAX_SHOTS];
	struct b2l_res_step step[B2L_PLAN_MAX_STEPS];
};
_Static_assert(sizeof(struct b2l_res_header) == 256, "results header");
_Static_assert(sizeof(struct b2l_res_shot) == 64, "shot record");
_Static_assert(sizeof(struct b2l_results) <= B2L_CAP_RES_BYTES, "results fit");

static inline int
b2l_plan_space(char c)
{
	return c == ' ' || c == '\t' || c == '\r';
}

static inline int
b2l_plan_word_eq(const char *w, uint32_t n, const char *lit)
{
	uint32_t i = 0;

	for (; i < n && lit[i]; i++) {
		if (w[i] != lit[i]) return 0;
	}
	return i == n && lit[i] == 0;
}

/* Signed decimal; returns 0 on success. */
static inline int
b2l_plan_number(const char *w, uint32_t n, int32_t *out)
{
	int64_t v = 0;
	uint32_t i = 0;
	int neg = 0;

	if (n && w[0] == '-') { neg = 1; i = 1; }
	if (i >= n || n - i > 9) return -1;
	for (; i < n; i++) {
		if (w[i] < '0' || w[i] > '9') return -1;
		v = v * 10 + (w[i] - '0');
	}
	*out = (int32_t)(neg ? -v : v);
	return 0;
}

/*
 * Parses up to len bytes (a NUL ends the text early). Returns 0, or the
 * 1-based line number of the first malformed line; the plan is then empty.
 * The plan must end with an explicit "restart" so a run always comes back.
 */
static inline uint32_t
b2l_plan_parse(const char *text, uint32_t len, struct b2l_plan *p)
{
	static const struct { const char *name; uint32_t op, args; } ops[] = {
		{"sleep", B2L_OP_SLEEP, 1}, {"frames", B2L_OP_FRAMES, 2}, {"settle", B2L_OP_SETTLE, 2},
		{"tap", B2L_OP_TAP, 2}, {"hold", B2L_OP_HOLD, 3}, {"swipe", B2L_OP_SWIPE, 5},
		{"key", B2L_OP_KEY, 1}, {"shot", B2L_OP_SHOT, 1}, {"restart", B2L_OP_RESTART, 0},
		{"trace", B2L_OP_TRACE, 1}, {"bootarg", B2L_OP_BOOTARG, 1},
	};
	static const char *keys[] = {"power", "volup", "voldown", "home"};
	uint32_t pos = 0, line = 0, ended = 0;

	p->seq = 0;
	p->count = 0;
	p->traces = 0;
	p->bootargs = 0;
	while (pos < len && text[pos]) {
		const char *w[7];
		uint32_t wl[7], words = 0;
		line++;
		while (pos < len && text[pos] && text[pos] != '\n') {
			while (pos < len && b2l_plan_space(text[pos])) pos++;
			if (pos >= len || !text[pos] || text[pos] == '\n' || text[pos] == '#') break;
			if (words == 7) goto bad;
			w[words] = text + pos;
			wl[words] = 0;
			while (pos < len && text[pos] && text[pos] != '\n' && !b2l_plan_space(text[pos])) {
				pos++;
				wl[words]++;
			}
			words++;
		}
		while (pos < len && text[pos] && text[pos] != '\n') pos++;     /* comment */
		if (pos < len && text[pos] == '\n') pos++;
		if (line == 1) {
			int32_t seq;
			if (words != 2 || !b2l_plan_word_eq(w[0], wl[0], "B2LPLAN1") ||
			    b2l_plan_number(w[1], wl[1], &seq) || seq <= 0) goto bad;
			p->seq = (uint32_t)seq;
			continue;
		}
		if (!words) continue;
		if (ended || p->count == B2L_PLAN_MAX_STEPS) goto bad;
		struct b2l_plan_step *s = &p->step[p->count];
		uint32_t k;
		for (k = 0; k < sizeof(ops) / sizeof(ops[0]); k++) {
			if (b2l_plan_word_eq(w[0], wl[0], ops[k].name)) break;
		}
		if (k == sizeof(ops) / sizeof(ops[0])) goto bad;
		for (uint32_t i = 0; i < 5; i++) s->a[i] = 0;
		for (uint32_t i = 0; i < B2L_PLAN_TEXT; i++) s->name[i] = 0;
		s->op = ops[k].op;
		s->line = line;
		if (s->op == B2L_OP_KEY) {
			uint32_t key;
			if (words != 2 && words != 3) goto bad;
			for (key = 0; key < 4; key++) {
				if (b2l_plan_word_eq(w[1], wl[1], keys[key])) break;
			}
			if (key == 4) goto bad;
			s->a[0] = (int32_t)key;
			s->a[1] = 100;
			if (words == 3 && (b2l_plan_number(w[2], wl[2], &s->a[1]) || s->a[1] <= 0 || s->a[1] > 20000)) goto bad;
		} else if (s->op == B2L_OP_BOOTARG) {
			uint32_t eq = 0, i;
			if (words != 2 || wl[1] >= B2L_PLAN_TEXT || p->bootargs++ == B2L_PLAN_MAX_TRACES) goto bad;
			for (i = 0; i < wl[1]; i++) {
				char c = w[1][i];
				if (c == '=' && !eq && i) { eq = i; }
				else if (!eq && !((c >= 'a' && c <= 'z') || (c >= '0' && c <= '9') || c == '_')) goto bad;
				else if (eq && eq != i && !(c >= '0' && c <= '9')) goto bad;
				s->name[i] = c;
			}
			if (!eq || eq + 1 >= wl[1]) goto bad;
		} else if (s->op == B2L_OP_SHOT || s->op == B2L_OP_TRACE) {
			int trace = s->op == B2L_OP_TRACE;
			/* Shot names fit the results record; trace names are p_comm, up to 16. */
			if (words != 2 || !wl[1] || wl[1] > (trace ? 16u : B2L_PLAN_NAME - 1)) goto bad;
			if (trace && p->traces++ == B2L_PLAN_MAX_TRACES) goto bad;
			for (uint32_t i = 0; i < wl[1]; i++) {
				char c = w[1][i];
				if (!((c >= 'a' && c <= 'z') || (c >= '0' && c <= '9') || c == '-' || c == '_' ||
				    (trace && ((c >= 'A' && c <= 'Z') || c == '.')))) goto bad;
				s->name[i] = c;
			}
		} else {
			if (words != ops[k].args + 1) goto bad;
			for (uint32_t i = 0; i < ops[k].args; i++) {
				if (b2l_plan_number(w[i + 1], wl[i + 1], &s->a[i]) || s->a[i] < 0) goto bad;
			}
			if ((s->op == B2L_OP_SLEEP || s->op == B2L_OP_HOLD || s->op == B2L_OP_SWIPE) &&
			    s->a[ops[k].args - 1] > 600000) goto bad;
			if ((s->op == B2L_OP_FRAMES || s->op == B2L_OP_SETTLE) && s->a[1] > 600000) goto bad;
			if (s->op == B2L_OP_SETTLE && s->a[1] < s->a[0]) goto bad;
			if (s->op == B2L_OP_RESTART) ended = 1;
		}
		p->count++;
	}
	if (!p->seq) {
		line = 1;
		goto bad;
	}
	if (!ended) {
		line++;         /* the missing "restart" after the last line */
		goto bad;
	}
	return 0;
bad:
	p->count = 0;
	return line ? line : 1;
}

/* Presented-display pixel to the 0..4095 digitizer scale; clamped. */
static inline int
b2l_plan_axis(int32_t px, uint32_t pixels)
{
	if (pixels < 2 || px <= 0) return 0;
	if ((uint32_t)px >= pixels - 1) return 4095;
	return (int)(((int64_t)px * 4095 + (pixels - 1) / 2) / (pixels - 1));
}

/* Placement after the HFS volume; 0 if the partition has no room. */
static inline uint64_t
b2l_capture_offset(uint64_t hfs_bytes, uint64_t partition_bytes)
{
	uint64_t start = (hfs_bytes + B2L_CAP_GAP + B2L_CAP_SHOT_ALIGN - 1) / B2L_CAP_SHOT_ALIGN * B2L_CAP_SHOT_ALIGN;

	if (!hfs_bytes || start < hfs_bytes || start > partition_bytes || partition_bytes - start < B2L_CAP_BYTES) {
		return 0;
	}
	return start;
}

#endif /* _B2L_PLAN_H */
