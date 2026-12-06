// SPDX-License-Identifier: GPL-3.0-or-later
/* XInput injection: see xinput_360.h. */
#include <xecore/xboxkrnl.h>

#include "../core/platform.h"
#include "detour.h"
#include "xinput_360.h"
#include "xa_stage.h"

void xa_flush_log(void); /* xa_plugin.c; driver thread only */

#define BARRIER() __asm__ __volatile__("lwsync" ::: "memory")

/* ordinals */
#define ORD_XInputdReadState 486          /* xboxkrnl.exe */
#define ORD_XamInputGetCapabilities 401   /* xam.xex (9199 has no ...GetCapabilitiesEx, ord 685) */
#define ORD_XamInputSetState 402          /* xam.xex */

/* XamUserBindDeviceCallback is not exported. XAM registers it with the kernel at boot, so its
 * address is read from the kernel's callback table below (a fixed address from the analysed
 * xam.xex did not match the XAM running on the console), and checked before use.
 * prologue: 7c8b2378 7ca42b78 54ca063f 41820010 (a disconnect flag in r6 picks unbind or bind) */
static const u32 XAM_BIND_SIG[4] = { 0x7c8b2378, 0x7ca42b78, 0x54ca063f, 0x41820010 };

/* The kernel's XAM input callbacks (kernel 9199): XAM registers them at boot, each through
 * its own export (ordinal 524 stores the Guide entry at 0x8013DB18, 525 the bind entry at
 * 0x8013DB1C: lis 0x8014 with a negative addi). Read as a table from 0x8013DB0C, +0x0c is the Guide button and +0x10
 * XamUserBindDeviceCallback, the layout this code was written against. The console's own
 * wireless driver calls the Guide entry, through the kernel's ordinal 632 (0x801037A8), with
 * (0x1000000N, 0, 0) when Guide is released after a short press (a 0x7D0 ms timer separates
 * the long press), from Usbd's DPC. So it only queues the work and is safe from any context,
 * unlike XamInputSendXenonButtonPress, which opens the guide synchronously and can block its
 * caller. */
#define K_XAM_INPUT_CALLBACKS 0x8013db0c
#define GUIDE_LONG_PRESS_MS 2000 /* held longer: the console's own power-menu path, not ours */
#define GUIDE_DEBOUNCE_MS 700    /* the controller repeats its Guide message: one press, one call */

/* After a Guide press, XAM's follow-up work blocked our driver thread in a kernel wait,
 * even with the Guide call made from another thread, and that thread is the one that
 * feeds XAM the input: a deadlock. The likely link is that the driver thread bound the
 * pads. So every XAM call (bind, unbind, Guide) goes through a thread of its own, on hw
 * thread 4, away from the driver thread (2); the driver thread only queues requests. */
#define XAM_THREAD_FLAGS (0x2 | (1u << 4) << 24)
#define XAM_THREAD_STACK 0x4000
#define XAM_QUEUE 16 /* requests: driver thread -> XAM thread (single producer/consumer) */
enum { REQ_BIND = 1, REQ_UNBIND, REQ_GUIDE, REQ_NOTIFY };

/* On-screen notifications (XNotifyQueueUI, xam ord 656 in every XAM version hiddriver360 supports).
 * Its prototype is (type, user index, u64 areas, text, context): the u64 is the third
 * argument, so it's declared u32 here to keep text and context in r6/r7 as XAM expects
 * (a ppc32 u64 would take a register pair). Type 14 shows text with the review icon. */
#define ORD_XNotifyQueueUI 656
#define NOTIFY_TYPE 14
#define NOTIFY_USER_ANY 0xff
#define NOTIFY_AREAS 1
static const char *const notify_text[XA_NOTIFY_COUNT] = {
	[XA_NOTIFY_STARTING] = "Wireless adapter: starting",
	[XA_NOTIFY_READY] = "Wireless adapter: ready",
	[XA_NOTIFY_NO_FIRMWARE] = "Wireless adapter: firmware missing",
	[XA_NOTIFY_NO_FIRMWARE_02FE] = "Wireless adapter: 02fe firmware missing",
	[XA_NOTIFY_NO_FIRMWARE_02E6] = "Wireless adapter: 02e6 firmware missing",
};
static u16 notify_wide[XA_NOTIFY_COUNT][40]; /* kept alive: the queue may hold the pointer */

/* our device contexts and controller ids, as hiddriver360 picks them */
#define CONTEXT_BASE 0x10000005
#define CONTROLLER_ID_BASE 0xa7553952

/* XINPUT_GAMEPAD (big-endian native, 12 bytes) */
struct xinput_gamepad {
	u16 buttons;
	u8 trigger_left, trigger_right;
	s16 stick_lx, stick_ly, stick_rx, stick_ry;
};

/* XINPUT button bits */
#define XI_DPAD_UP 0x0001
#define XI_DPAD_DOWN 0x0002
#define XI_DPAD_LEFT 0x0004
#define XI_DPAD_RIGHT 0x0008
#define XI_START 0x0010
#define XI_BACK 0x0020
#define XI_THUMB_L 0x0040
#define XI_THUMB_R 0x0080
#define XI_SHOULDER_L 0x0100
#define XI_SHOULDER_R 0x0200
#define XI_A 0x1000
#define XI_B 0x2000
#define XI_X 0x4000
#define XI_Y 0x8000

#define XI_DEVTYPE_GAMEPAD 1
#define XI_DEVSUBTYPE_GAMEPAD 1
/* ERROR_SUCCESS, ERROR_DEVICE_NOT_CONNECTED, ERROR_INVALID_PARAMETER: from xboxkrnl_types.h */

struct xpad {
	volatile u32 active;
	u32 context;
	u32 user_index;
	volatile u32 packet;
	struct xinput_gamepad state; /* written by the driver thread, read by the hook */
	u64 guide_down_ms;           /* driver thread: when Guide went down, 0 = up */
	u64 guide_sent_ms;           /* driver thread: when we last asked for the guide */
	volatile u32 rumble_pending; /* XamInputSetState -> driver thread */
	volatile u8 rumble_left, rumble_right;
};

static struct xpad g_xpad[4];

/* Debug switches, writable over xbdm (addresses: llvm-nm out/xa.exe): a per-hook enable bit
 * (1 = our behaviour, 0 = pass through) and call counters, to narrow a problem down to one
 * hook without rebuilding. The enable bits (read, caps, set) also decide which hooks
 * xa_xinput_init installs: build.sh installs all three by default (XA_HOOKS=read for input
 * only); without its defines, only the input hook. */
#ifndef XA_HOOK_CAPS
#define XA_HOOK_CAPS 0
#endif
#ifndef XA_HOOK_SET
#define XA_HOOK_SET 0
#endif
__attribute__((used)) volatile u32 xa_xi_on[3] = { XA_STAGE >= 6, XA_STAGE >= 6 ? XA_HOOK_CAPS : 0,
								  XA_STAGE >= 6 ? XA_HOOK_SET : 0 };
__attribute__((used)) volatile u32 xa_xi_calls[3];                  /* read, caps, set */
__attribute__((used)) volatile u32 xa_xi_read_ctx[4];              /* distinct read contexts seen */
__attribute__((used)) volatile u32 xa_guide = 1;                   /* 0 = Guide does nothing */

/* resolved kernel/XAM functions */
static int (*pXamUserBind)(u32 controller_id, u32 context, u8 category, int disconnect,
			   u8 *user_index);
static void (*pGuideCallback)(u32 context, u32 zero1, u32 zero2);
static void (*pXNotifyQueueUI)(u32 type, u32 user, u32 areas, const u16 *text, void *context);
static volatile u32 xam_queue[XAM_QUEUE]; /* (request << 8) | slot */
static volatile u32 xam_head, xam_tail;
static volatile u32 xam_stop, xam_running;

/* originals, reached through the trampolines */
typedef long (*read_state_t)(u32 ctx, u32 *packet, struct xinput_gamepad *out); /* 9199: three arguments */
typedef u32 (*caps_t)(u32 user, u32 flags, void *caps); /* 9199: no leading unk argument */
typedef u32 (*set_state_t)(u32 user, u32 flags, void *state, u8 amp, u8 freq, u8 off);

static struct detour d_read, d_caps, d_set;
/* the last XamInputSetState call, for the log (written in the hook) */
static volatile u32 set_user, set_motors, set_status;

/* thunks (thunks.s) */
u32 XaXamThread(void *context);
long XaReadStateHook(u32 ctx, u32 *packet, struct xinput_gamepad *out);
u32 XaCapsHook(u32 user, u32 flags, void *caps);
u32 XaSetStateHook(u32 user, u32 flags, void *state, u8 amp, u8 freq, u8 off);

#define HOOK __attribute__((used, noinline))

static struct xpad *pad_by_context(u32 ctx)
{
	for (int i = 0; i < 4; i++)
		if (g_xpad[i].active && g_xpad[i].context == ctx)
			return &g_xpad[i];
	return NULL;
}

static struct xpad *pad_by_user(u32 user)
{
	if ((user & 0xff) == 0xff)
		user = 0;
	for (int i = 0; i < 4; i++)
		if (g_xpad[i].active && g_xpad[i].user_index == user)
			return &g_xpad[i];
	return NULL;
}

/* ---- the hooks (C bodies behind the NV64 thunks) --------------------------------------- */

HOOK long XaReadStateHookC(u32 ctx, u32 *packet, struct xinput_gamepad *out)
{
	struct xpad *p = ctx >= CONTEXT_BASE ? pad_by_context(ctx) : NULL;

	xa_xi_calls[0]++;
	for (int i = 0; i < 4; i++) {
		if (xa_xi_read_ctx[i] == ctx)
			break;
		if (!xa_xi_read_ctx[i]) {
			xa_xi_read_ctx[i] = ctx;
			break;
		}
	}
	if (!p || !xa_xi_on[0])
		return ((read_state_t)d_read.trampoline)(ctx, packet, out);
	if (!out)
		return ERROR_INVALID_PARAMETER;

	BARRIER();
	*out = p->state;
	if (packet)
		*packet = ++p->packet;
	/* 9199's XInputdReadState has no fourth argument: r6 is not ours to write through */
	/* no XAM calls here: XAM holds its input lock while it polls us (the Guide button is
	 * handled by the driver thread, see xa_xinput_update) */
	return 0;
}

HOOK u32 XaCapsHookC(u32 user, u32 flags, void *caps)
{
	u32 status = ((caps_t)d_caps.trampoline)(user, flags, caps);
	struct xpad *p;
	u8 *c = caps;

	xa_xi_calls[1]++;
	if (status != ERROR_DEVICE_NOT_CONNECTED || !caps || !xa_xi_on[1])
		return status;
	p = pad_by_user(user);
	if (!p)
		return status;

	/* XINPUT_CAPABILITIES: Type, SubType, Flags (u16), then XINPUT_GAMEPAD and the vibration
	 * state. XAM's own path writes that first word as Type/SubType/Flags too. */
	memset(c, 0, 4 + sizeof(struct xinput_gamepad) + 4);
	c[0] = XI_DEVTYPE_GAMEPAD;
	c[1] = XI_DEVSUBTYPE_GAMEPAD;
	return ERROR_SUCCESS;
}

HOOK u32 XaSetStateHookC(u32 user, u32 flags, void *state, u8 amp, u8 freq, u8 off)
{
	u32 status = ((set_state_t)d_set.trampoline)(user, flags, state, amp, freq, off);
	struct xpad *p = pad_by_user(user);
	u8 *s = state;

	set_user = user;
	set_motors = s ? (u32)s[0] << 24 | (u32)s[1] << 16 | (u32)s[2] << 8 | s[3] : 0;
	set_status = status;
	xa_xi_calls[2]++;
	if (!p || !xa_xi_on[2])
		return status;
	/* XINPUT_VIBRATION: wLeftMotorSpeed, wRightMotorSpeed (u16, 0..65535) */
	if (s) {
		p->rumble_left = (u8)(((u32)(s[0] << 8 | s[1]) * 100) / 65535);
		p->rumble_right = (u8)(((u32)(s[2] << 8 | s[3]) * 100) / 65535);
		BARRIER();
		p->rumble_pending = 1;
	}
	return ERROR_SUCCESS;
}

/* ---- finding XamUserBindDeviceCallback in the running XAM --------------------------------
 * On the test console the kernel's table slots stayed empty and the address from the
 * analysed xam.xex held other code. So look for the prologue in the XAM that is loaded,
 * and log the live code around the questions that are still open. */
#define ORD_MmIsAddressValid 191
typedef u32 (*valid_t)(const void *address); /* a BOOLEAN: only the low byte counts */

static void dump_code(valid_t valid, const char *what, u32 addr, int lines)
{
	for (int i = 0; i < lines; i++, addr += 16) {
		const u32 *w = (const u32 *)addr;

		if ((addr & 3) || !(valid((void *)addr) & 0xff) || !(valid((void *)(addr + 15)) & 0xff)) {
			xa_log("diag: %s %08x: not readable\n", what, addr);
			return;
		}
		xa_log("diag: %s %08x: %08x %08x %08x %08x\n", what, addr, w[0], w[1], w[2], w[3]);
	}
}

/* the one place in the XAM image that starts with XAM_BIND_SIG, or 0 if none or several */
static u32 find_bind(HANDLE krnl, HANDLE xam)
{
	/* LDR_DATA_TABLE_ENTRY: image base at +0x1C, image size at +0x20 */
	u32 base = *(const u32 *)((const u8 *)xam + 0x1C);
	u32 size = *(const u32 *)((const u8 *)xam + 0x20);
	u32 found = 0, hits = 0, p;
	void *fn = 0;
	valid_t valid;

	XexGetProcedureAddress(krnl, ORD_MmIsAddressValid, &fn);
	valid = (valid_t)fn;
	xa_log("diag: xam image %08x size %08x\n", base, size);
	if (!valid || (base >> 24) != 0x81 || size < 0x1000 || size > 0x800000)
		return 0;
	for (p = base; p < base + size; p += 0x1000) {
		u32 end = p + 0x1000;
		int next_ok;

		if (!(valid((void *)p) & 0xff))
			continue;
		next_ok = end < base + size && (valid((void *)end) & 0xff);
		for (u32 a = p; a < end && (next_ok || a + 16 <= end); a += 4) {
			const u32 *w = (const u32 *)a;

			if (w[0] != XAM_BIND_SIG[0] || w[1] != XAM_BIND_SIG[1] ||
			    w[2] != XAM_BIND_SIG[2] || w[3] != XAM_BIND_SIG[3])
				continue;
			if (++hits <= 4)
				dump_code(valid, "match", a, 4);
			found = a;
		}
	}
	xa_log("diag: %u match(es) for the bind prologue\n", hits);

	for (u32 ord = 524; ord <= 525; ord++) {
		fn = 0;
		XexGetProcedureAddress(krnl, ord, &fn);
		dump_code(valid, ord == 524 ? "ord524" : "ord525", (u32)fn, 3);
	}
	dump_code(valid, "table", K_XAM_INPUT_CALLBACKS, 2);
	fn = 0;
	XexGetProcedureAddress(krnl, ORD_XInputdReadState, &fn);
	dump_code(valid, "read", (u32)fn, 2);
	fn = 0;
	XexGetProcedureAddress(xam, ORD_XamInputGetCapabilities, &fn);
	dump_code(valid, "caps", (u32)fn, 2);
	fn = 0;
	XexGetProcedureAddress(xam, ORD_XamInputSetState, &fn);
	dump_code(valid, "set", (u32)fn, 2);
	return hits == 1 ? found : 0;
}

/* a hook that freezes the console takes the unsaved log with it: save before and after
 * each one, with a pause so the next step is a separate event */
/* Keep each hook checkpoint independently flushed, without a full second of idle time. */
#define HOOK_GAP_MS 100

static void checkpoint(const char *what)
{
	xa_log("xinput: %s\n", what);
	xa_flush_log();
	xa_sleep_ms(HOOK_GAP_MS);
}

/* ---- interface ------------------------------------------------------------------------- */

int xa_xinput_init(void)
{
	HANDLE krnl, xam;
	void *read_state = 0, *caps = 0, *set_state = 0;
	u32 *cb = (u32 *)K_XAM_INPUT_CALLBACKS;
	u32 *bind;
	int err = 0;

	if (XexGetModuleHandle("xboxkrnl.exe", &krnl) < 0 ||
	    XexGetModuleHandle("xam.xex", &xam) < 0) {
		xa_log("xinput: no module handle\n");
		return -XA_ENODEV;
	}
	XexGetProcedureAddress(krnl, ORD_XInputdReadState, &read_state);
	XexGetProcedureAddress(xam, ORD_XamInputGetCapabilities, &caps);
	XexGetProcedureAddress(xam, ORD_XamInputSetState, &set_state);
	XexGetProcedureAddress(xam, ORD_XNotifyQueueUI, (void *)&pXNotifyQueueUI); /* optional */
	if (!read_state || !caps || !set_state) {
		xa_log("xinput: read=%08x caps=%08x set=%08x\n", (u32)read_state, (u32)caps,
		       (u32)set_state);
		return -XA_ENODEV;
	}
	{
		u32 addr = cb[4];

		if ((addr >> 24) != 0x81 || (addr & 3))
			addr = find_bind(krnl, xam);
		bind = (u32 *)addr;
	}
	if (!bind || bind[0] != XAM_BIND_SIG[0] || bind[1] != XAM_BIND_SIG[1] ||
	    bind[2] != XAM_BIND_SIG[2] || bind[3] != XAM_BIND_SIG[3]) {
		xa_log("xinput: no usable bind callback (table %08x %08x %08x %08x %08x)\n", cb[0],
		       cb[1], cb[2], cb[3], cb[4]);
		return -XA_EINVAL;
	}
	pXamUserBind = (void *)bind;

	/* the Guide entry sits next to the bind entry; without the table there is none */
	if (cb[4] == (u32)bind && (cb[3] >> 24) == 0x81)
		pGuideCallback = (void *)cb[3];
	xa_log("xinput: bind callback %08x ok, guide callback %08x\n", (u32)bind,
	       (u32)pGuideCallback);

	/* the XAM thread makes every XAM call from here on */
	{
		HANDLE thread;
		u32 tid;

		u32 st = (u32)ExCreateThread(&thread, XAM_THREAD_STACK, &tid, 0, (void *)XaXamThread,
					     0, XAM_THREAD_FLAGS);

		xa_log("xinput: XAM thread create status %08x\n", st);
	}

	if (xa_xi_on[0]) {
		checkpoint("installing the read hook (kernel)");
		err = detour_install(&d_read, "XInputdReadState", read_state, (void *)XaReadStateHook);
		checkpoint("read hook step survived");
	}
	if (!err && xa_xi_on[1]) {
		checkpoint("installing the capabilities hook (XAM)");
		err = detour_install(&d_caps, "XamInputGetCapabilities", caps, (void *)XaCapsHook);
		checkpoint("capabilities hook step survived");
	}
	if (!err && xa_xi_on[2]) {
		checkpoint("installing the set-state hook (XAM)");
		err = detour_install(&d_set, "XamInputSetState", set_state, (void *)XaSetStateHook);
		checkpoint("set-state hook step survived");
	}
	xa_log("xinput: installed read=%d caps=%d set=%d\n", xa_xi_on[0], xa_xi_on[1], xa_xi_on[2]);
	if (err) {
		/* leave no half-patched kernel behind */
		detour_remove(&d_set);
		detour_remove(&d_caps);
		detour_remove(&d_read);
		xa_log("xinput: hook install failed: %d\n", err);
		return err;
	}
	xa_log("xinput: hooks installed\n");
	return 0;
}

void xa_xinput_shutdown(void)
{
	/* stop our hook logic first, then let any in-flight hook call drain before we restore
	 * the original bytes (a thread caught mid-trampoline as it's rewritten would crash) */
	xa_xi_on[0] = xa_xi_on[1] = xa_xi_on[2] = 0;
	xam_stop = 1;
	BARRIER();
	for (int i = 0; i < 4; i++)
		g_xpad[i].active = 0;
	xa_sleep_ms(150); /* let any in-flight hook call return before rewriting the code */
	for (int i = 0; i < 50 && xam_running; i++)
		xa_sleep_ms(20);
	if (xam_running)
		xa_log("xinput: XAM thread still busy in XAM\n");
	detour_remove(&d_set);
	detour_remove(&d_caps);
	detour_remove(&d_read);
	xa_log("xinput: hooks removed\n");
}

/* driver thread: queue a request for the XAM thread; false if the queue is full */
static bool xam_request(u32 req, int slot)
{
	u32 head = xam_head;
	u32 depth = head - xam_tail;

	if (!xam_running || depth >= XAM_QUEUE) {
		xa_log("trace: XAM enqueue REJECT req=%u slot=%d running=%u depth=%u\n",
		       req, slot, xam_running, depth);
		return false;
	}
	xam_queue[head % XAM_QUEUE] = req << 8 | (u32)slot;
	BARRIER();
	xam_head = head + 1;
	xa_log("trace: XAM enqueue req=%u slot=%d head=%u tail=%u depth=%u\n",
	       req, slot, head + 1, xam_tail, depth + 1);
	return true;
}

/* before handing over to the next build: unbind every pad in XAM, wait for the XAM
 * thread to do it, then remove the hooks */
void xa_xinput_release(void)
{
	for (int i = 0; i < 4; i++)
		xa_xinput_unbind(i);
	for (int i = 0; i < 100 && xam_running && xam_tail != xam_head; i++)
		xa_sleep_ms(10);
	xa_xinput_shutdown();
}

int xa_xinput_bind(int slot)
{
	/* XInput may become available just before its worker thread starts. */
	for (int i = 0; i < 50 && !xam_running; i++)
		xa_sleep_ms(10);
	if (!pXamUserBind || !xam_request(REQ_BIND, slot)) {
		xa_log("xinput: pad %d not bound (XAM thread not ready)\n", slot);
		return -1;
	}
	return 0;
}

void xa_xinput_unbind(int slot)
{
	struct xpad *p = &g_xpad[slot];

	if (!p->active)
		return;
	p->active = 0; /* the read hook stops serving it now; XAM hears it on the XAM thread */
	BARRIER();
	xam_request(REQ_UNBIND, slot);
}

/* XAM thread: the bodies of the requests */
static void do_bind(int slot)
{
	struct xpad *p = &g_xpad[slot];
	u8 user = 0xff;

	/* without the read hook XAM would poll the kernel about a device it doesn't know */
	if (!xa_xi_on[0]) {
		xa_log("xinput: pad %d not bound: hooks are off at this stage\n", slot);
		return;
	}
	{
		struct xinput_gamepad saved_state = p->state;
		u64 saved_guide_down_ms = p->guide_down_ms;
		memset(p, 0, sizeof(*p));
		p->state = saved_state; /* input may have arrived during the console intro */
		p->guide_down_ms = saved_guide_down_ms;
	}
	p->context = CONTEXT_BASE + slot;
	pXamUserBind(CONTROLLER_ID_BASE + slot, p->context, 0, 0, &user);
	p->user_index = user == 0xff ? 0 : user;
	BARRIER();
	p->active = 1;
	xa_log("xinput: pad %d bound as user %d\n", slot, p->user_index);
}

static void do_unbind(int slot)
{
	pXamUserBind(CONTROLLER_ID_BASE + slot, CONTEXT_BASE + slot, 0, 1 /* disconnect */, 0);
	xa_log("xinput: pad %d unbound\n", slot);
}

void xa_xinput_notify(int msg)
{
	/* XNotifyQueueUI can race the dashboard UI heap during early boot on 9199. */
	xa_log("xinput: notification %d suppressed (startup UI disabled)\n", msg);
}

static void do_notify(int msg)
{
	u16 *w = notify_wide[msg];
	const char *s = notify_text[msg];
	int i;
	u64 started = xa_now_ms();

	xa_log("trace: do_notify BEGIN msg=%d text=%s XNotifyQueueUI=%08x\n",
	       msg, s, (u32)pXNotifyQueueUI);
	if (!pXNotifyQueueUI) {
		xa_log("trace: do_notify ABORT no XNotifyQueueUI export\n");
		return;
	}
	for (i = 0; s[i] && i < (int)ARRAY_SIZE(notify_wide[0]) - 1; i++)
		w[i] = (u8)s[i];
	w[i] = 0;
	pXNotifyQueueUI(NOTIFY_TYPE, NOTIFY_USER_ANY, NOTIFY_AREAS, w, 0);
	xa_log("xinput: notified \"%s\"\n", s);
	xa_log("trace: do_notify END msg=%d elapsed=%u ms\n",
	       msg, (u32)(xa_now_ms() - started));
}

/* Experiment for 9199: popups asked for from the system XAM thread never appeared, so ask
 * from a short-lived thread created without the system-thread flag (0x2). It enters
 * through the XAM thread's thunk, with context = message + 1. */
static int show_notify(int msg)
{
	HANDLE thread;
	u32 tid = 0;
	u64 started = xa_now_ms();
	u32 st = (u32)ExCreateThread(&thread, XAM_THREAD_STACK, &tid, 0, (void *)XaXamThread,
				     (void *)(msg + 1), 0);

	xa_log("xinput: popup thread for message %d: status %08x\n", msg, st);
	xa_log("trace: popup thread create msg=%d elapsed=%u ms tid=%u\n",
	       msg, (u32)(xa_now_ms() - started), tid);
	if (st >> 31)
		return (int)st;
	NtClose(thread);
	return 0;
}

/* the XAM thread: runs the driver thread's requests in order */
HOOK u32 XaXamThreadC(void *context)
{
	if (context) { /* a popup thread, see show_notify */
		do_notify((int)context - 1);
		ExTerminateThread(0);
		return 0;
	}
	xam_running = 1;
	xa_log("xinput: XAM thread running; startup notifications disabled\n");
	while (!xam_stop) {
		while (xam_tail != xam_head) {
			u32 r = xam_queue[xam_tail % XAM_QUEUE];
			int slot = r & 3;

			BARRIER();
			xam_tail++;
			xa_log("trace: XAM dequeue req=%u slot=%d head=%u tail=%u depth=%u\n",
			       r >> 8, slot, xam_head, xam_tail, xam_head - xam_tail);
			xa_log("trace: XAM dequeue req=%u slot=%d head=%u tail=%u depth=%u\n",
			       r >> 8, slot, xam_head, xam_tail, xam_head - xam_tail);
			if (r >> 8 == REQ_BIND)
				do_bind(slot);
			else if (r >> 8 == REQ_UNBIND)
				do_unbind(slot);
			else if (r >> 8 == REQ_GUIDE && pGuideCallback)
				pGuideCallback(CONTEXT_BASE + slot, 0, 0);
			else if (r >> 8 == REQ_NOTIFY)
				show_notify((int)(r & 0xff));
		}
		xa_sleep_ms(10);
	}
	xam_running = 0;
	BARRIER();
	ExTerminateThread(0);
	return 0;
}

void xa_xinput_update(int slot, const struct gip_gamepad_state *s)
{
	struct xpad *p = &g_xpad[slot];
	struct xinput_gamepad g;
	u16 b = s->buttons;
	u16 x = 0;

	if (b & GIP_GP_BTN_A) x |= XI_A;
	if (b & GIP_GP_BTN_B) x |= XI_B;
	if (b & GIP_GP_BTN_X) x |= XI_X;
	if (b & GIP_GP_BTN_Y) x |= XI_Y;
	if (b & GIP_GP_BTN_MENU) x |= XI_START;
	if (b & GIP_GP_BTN_VIEW) x |= XI_BACK;
	if (b & GIP_GP_BTN_DPAD_U) x |= XI_DPAD_UP;
	if (b & GIP_GP_BTN_DPAD_D) x |= XI_DPAD_DOWN;
	if (b & GIP_GP_BTN_DPAD_L) x |= XI_DPAD_LEFT;
	if (b & GIP_GP_BTN_DPAD_R) x |= XI_DPAD_RIGHT;
	if (b & GIP_GP_BTN_BUMPER_L) x |= XI_SHOULDER_L;
	if (b & GIP_GP_BTN_BUMPER_R) x |= XI_SHOULDER_R;
	if (b & GIP_GP_BTN_STICK_L) x |= XI_THUMB_L;
	if (b & GIP_GP_BTN_STICK_R) x |= XI_THUMB_R;

	g.buttons = x;
	g.trigger_left = (u8)((u32)s->trigger_left * 255 / 1023);
	g.trigger_right = (u8)((u32)s->trigger_right * 255 / 1023);
	g.stick_lx = s->stick_left_x;
	g.stick_ly = s->stick_left_y;
	g.stick_rx = s->stick_right_x;
	g.stick_ry = s->stick_right_y;

	p->state = g;
	BARRIER();

	/* Guide: on release after a short press, like the console's own wireless driver */
	if (s->guide) {
		if (!p->guide_down_ms)
			p->guide_down_ms = xa_now_ms();
	} else if (p->guide_down_ms) {
		u64 held = xa_now_ms() - p->guide_down_ms;

		p->guide_down_ms = 0;
		if (p->active && held < GUIDE_LONG_PRESS_MS && xa_guide && pGuideCallback &&
		    xa_now_ms() - p->guide_sent_ms >= GUIDE_DEBOUNCE_MS) {
			p->guide_sent_ms = xa_now_ms();
			xa_log("xinput: pad %d guide\n", slot);
			xam_request(REQ_GUIDE, slot);
		}
	}
}

bool xa_xinput_take_rumble(int slot, u8 *left, u8 *right)
{
	struct xpad *p = &g_xpad[slot];
	static u32 seen, logged;
	static u64 last;
	u32 calls = xa_xi_calls[2];

	/* driver thread: report SetState calls, at most one line a second */
	if (calls != seen && logged < 60 && xa_now_ms() - last >= 1000) {
		seen = calls;
		last = xa_now_ms();
		logged++;
		xa_log("rumble: %u SetState calls; last: user %08x motors %08x status %08x; pad %d is user %d\n",
		       calls, set_user, set_motors, set_status, slot, p->user_index);
	}
	if (!p->rumble_pending)
		return false;
	p->rumble_pending = 0;
	BARRIER();
	*left = p->rumble_left;
	*right = p->rumble_right;
	return true;
}
