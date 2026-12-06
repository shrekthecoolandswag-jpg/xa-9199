// SPDX-License-Identifier: GPL-3.0-or-later
/*
 * xa: the Xbox Wireless Adapter driver as an Xbox 360 system DLL (kernel 9199).
 *
 * A class driver linked into the kernel's runtime USB driver list claims the adapter
 * (045e:02fe). AddDevice opens its endpoints; a driver thread then runs the portable
 * core (core/): firmware upload (the file next to xa.xex), radio, pairing, controllers.
 * Controller state lands in g_xa.pads; g_xa and the log ring are read over xbdm.
 *
 * Kernel context rules (see docs/INTERNALS.md): every kernel -> plugin call goes through
 * an NV64 thunk (thunks.s); the driver thread is pinned to a hw thread; Usbd callbacks
 * run on Usbd's DPC and only set flags; the thread reaches Usbd only through
 * platform_360.c's call queue.
 */
#include <stdlib.h>

#include <xecore/xboxkrnl.h>

#include "../core/gip.h"
#include "../core/platform.h"
#include "platform_360.h"
#include "detour.h"
#include "xinput_360.h"
#include "xa_stage.h"

#define BARRIER() __asm__ __volatile__("lwsync" ::: "memory")

#define ADAPTER_VID 0x045E
#define EP_IN_CMD (XA_MT_EP_IN_CMD | 0x80)
#define EP_IN_WLAN (XA_MT_EP_IN_WLAN | 0x80)
#define EP_MAX_PACKET 512

/* the slim (2017) and the original (2015) Xbox Wireless Adapter for Windows: the same driver,
 * each with its own firmware, as in xone */
static const struct {
	u16 pid;
	const char *firmware;
	int no_firmware; /* the notification when it's plugged in and its firmware is missing */
} adapters[] = {
	{ 0x02FE, "xone_dongle_02fe.bin", XA_NOTIFY_NO_FIRMWARE_02FE },
	{ 0x02E6, "xone_dongle_02e6.bin", XA_NOTIFY_NO_FIRMWARE_02E6 },
};

/* the firmware is looked for next to xa.xex first, then in Apps\xadapter on the HDD and
 * each USB drive */
#define FIRMWARE_DIR "\\Apps\\xadapter\\"
#define FIRMWARE_PATH_MAX 260
#define FIRMWARE_MAX 0x20000
static const char *const firmware_roots[] = {
	"\\Device\\Harddisk0\\Partition1", "\\Device\\Mass0", "\\Device\\Mass1", "\\Device\\Mass2",
};
/* LDR_DATA_TABLE_ENTRY, as far as the module's full path (the module handle points to it) */
struct ldr_entry {
	u32 links[6];
	void *nt_headers;
	u8 *image_base;
	u32 image_size;
	u16 full_name_length; /* bytes */
	u16 full_name_max;
	const u16 *full_name;
};

/* ExCreateThread: system thread, pinned to hw thread 2 (affinity mask in the top byte) */
#define THREAD_FLAGS (0x2 | (1u << 2) << 24)
#define THREAD_STACK 0x10000
/* The driver thread's priority. Hw thread 2 is also Usbd's DPC processor and home to a
 * XAM worker-pool thread (priority 6) and the title's workers. At the default 5 the
 * driver thread starved whenever the guide opened (that XAM worker kept the processor
 * busy): no input, the controller dropped, and the guide waited on it. A system-process
 * thread may only go up to 9 (the base is clamped to the process's 2..9 range), which is above that worker.
 * It still only runs in short bursts (2 ms sleeps, drain_rx capped). */
#define THREAD_PRIORITY 9
/* KTHREAD fields (kernel 9199, KeSetBasePriorityThread): current priority, and the
 * process base / lowest / highest base priority the increment is clamped to */
#define KTHREAD_PRIORITY 0x70
#define KTHREAD_PRIORITY_MIN 0xc8
#define KTHREAD_PRIORITY_BASE 0xc9
#define KTHREAD_PRIORITY_MAX 0xca
/* frames handed to the core per loop pass, so commands and the heartbeat still run
 * while a backlog drains */
#define DRAIN_MAX 64

/* ---- kernel 9199 ------------------------------------------------------------------------ */
/* Retail kernel 9199 (image base 0x80040000, flat image at 0x80000000). start() checks the code
 * and data around these before it links or hooks anything. */
/* LIST_ENTRY head of the runtime class-driver list. UsbdSelectClassDriver (0x800CD3C0) picks
 * the console's own drivers with a fixed switch, and only for a device it doesn't know calls
 * the list walk (0x800CD360), which loads this head (lis 0x8015; addi -0x2518) and calls each
 * entry's match at +0x14 with (interface descriptor, device descriptor). Usbd init makes it an
 * empty list (0x800CF77C). */
#define K_DRIVER_LIST 0x8014DAE8
/* Usbd's own DPC: its controller object (0x8013AD60) holds it at +0x13C, routine 0x800CC2E0.
 * KeInitializeDpc sets the type (0x0013) and Usbd then sets byte 3 (target processor + 1) to 3,
 * i.e. hardware thread 2. */
#define K_USBD_TIMER_DPC 0x8013AE9C
#define K_USBD_DPC_ROUTINE 0x800CC2E0
/* the console's wireless (FF/5D/81) driver entry: flags at +8, add-device at +0x0C */
#define K_WGC_DRIVER 0x801324F8
#define K_WGC_ADD_DEVICE 0x800E8A10
/* Retail 9199 USB structures and private root-hub event routine. */
#define K_USBD_ROOT_HUB_TABLE 0x8014DCD0
#define K_USBD_ROOT_HUB_POOL 0x8014DB38
#define K_USBD_ROOT_HUB_POOL_SIZE 0x11200
#define K_USBD_MARK_PORT 0x800CEA20
#define K_USBD_ADD_PORT 0x800CE548
#define K_USBD_PORT_EVENT 0x800CEC10
#define K_USBD_ADDRESS_TABLE 0x8014DB40
#define K_USBD_ADDRESS_COUNT 96
#define K_USBD_RECORD_COUNT 96
#define K_USBD_RECORD_SIZE 16
/* at boot the drives or XAM may not be ready the moment launch.xex loads us */
#define BOOT_RETRY_MS 30000
#define ORD_XamIsCurrentTitleDash 462
#define ORD_HalReturnToFirmware 40
#define ORD_HalIsExecutingPowerDownDpc 615
#define ORD_HalRegisterPowerDownCallback 637
#define ORD_HalRegisterXamPowerDownCallback 701
#define DASHBOARD_SETTLE_MS 1500

/* after the firmware starts, how long the 360 gets to notice the chip re-enumerating */
#define REENUMERATE_WAIT_MS 1000

/* thunks (thunks.s) */
void XaLinkDpc(struct kdpc360 *dpc, void *context, void *arg1, void *arg2);
u32 XaMatch(const u8 *ifdesc, const u8 *devdesc, struct usbd_class_driver *self);
void XaAddDevice(void *node);
void XaRemoveDevice(void *node);
long XaCloseDone(struct usbd_transfer *t, long status);
u32 XaThread(void *context);
void XaHalReturnToFirmwareHook(u32 routine);
/* HAL detour entry: preserve the kernel's 64-bit nonvolatile register values. */
__asm__(
	".text\n"
	".globl XaHalReturnToFirmwareHook\n"
	".p2align 2\n"
	"XaHalReturnToFirmwareHook:\n"
	"mflr 0\n"
	"stwu 1, -176(1)\n"
	"stw 0, 168(1)\n"
	"std 14, 16(1)\n"
	"std 15, 24(1)\n"
	"std 16, 32(1)\n"
	"std 17, 40(1)\n"
	"std 18, 48(1)\n"
	"std 19, 56(1)\n"
	"std 20, 64(1)\n"
	"std 21, 72(1)\n"
	"std 22, 80(1)\n"
	"std 23, 88(1)\n"
	"std 24, 96(1)\n"
	"std 25, 104(1)\n"
	"std 26, 112(1)\n"
	"std 27, 120(1)\n"
	"std 28, 128(1)\n"
	"std 29, 136(1)\n"
	"std 30, 144(1)\n"
	"std 31, 152(1)\n"
	"bl XaHalReturnToFirmwareHookC\n"
	"ld 14, 16(1)\n"
	"ld 15, 24(1)\n"
	"ld 16, 32(1)\n"
	"ld 17, 40(1)\n"
	"ld 18, 48(1)\n"
	"ld 19, 56(1)\n"
	"ld 20, 64(1)\n"
	"ld 21, 72(1)\n"
	"ld 22, 80(1)\n"
	"ld 23, 88(1)\n"
	"ld 24, 96(1)\n"
	"ld 25, 104(1)\n"
	"ld 26, 112(1)\n"
	"ld 27, 120(1)\n"
	"ld 28, 128(1)\n"
	"ld 29, 136(1)\n"
	"ld 30, 144(1)\n"
	"ld 31, 152(1)\n"
	"lwz 0, 168(1)\n"
	"mtlr 0\n"
	"addi 1, 1, 176\n"
	"blr\n"
);
/* a kernel call with nine arguments, the ninth placed where the 360 ABI reads it */
long xa_kcall9(const u32 args[9], void *fn);

#define BODY __attribute__((used, noinline))

struct usbd_api usbd;
static void (*pXexUnloadAndExit)(HANDLE module); /* XexUnloadImageAndExitThread, ord 418 */
static HANDLE g_self;                            /* our own module handle */
#define ORD_XexUnloadImageAndExitThread 418

/* ---- status block, read over xbdm (magic "XA36"); initialised, so .data isn't empty ---- */

enum xa_state {
	XA_STARTED = 1, XA_RESOLVE_FAILED, XA_CODE_MISMATCH, XA_WAITING, XA_ADDED,
	XA_FIRMWARE, XA_REENUMERATING, XA_RADIO, XA_RUNNING, XA_REMOVED, XA_FAILED,
	XA_NO_FIRMWARE, XA_RELEASED,
};

/* this build's module name (build.sh XA_SLOT: each build loads under its own name and
 * base, so a new build can replace a running one without a reboot) */
#ifndef XA_NAME
#define XA_NAME "xa.xex"
#endif

struct xa_pad {
	u32 connected;
	u32 wcid;
	u32 packets;
	u16 buttons; /* GIP_GP_BTN_* */
	u8 guide;
	u8 reserved;
	u16 trigger_left, trigger_right; /* 0..1023 */
	s16 stick_left_x, stick_left_y, stick_right_x, stick_right_y;
};

struct xa_status {
	u32 magic;
	u32 version;
	volatile u32 state;
	u32 node;
	u32 adds, removes, match_calls;
	s32 last_error;
	u32 firmware_size;
	u32 rx_cmd, rx_wlan, rx_errors;
	u32 log_addr;
	s32 open_status[4];
	volatile u32 cmd_reset_node; /* xbdm writes a device node: re-enumerate it */
	volatile u32 cmd_pairing;    /* xbdm writes 1: pairing on */
	u32 heartbeat;
	struct xa_pad pads[4];
	/* debug: with hold set, a USB removal stops before each step until xbdm writes
	 * cmd_step = 1 (xa.py step), so a freeze can be pinned to one Usbd call */
	volatile u32 hold;
	volatile u32 cmd_step;
	u32 no_led; /* testing: never send the LED command (xa.py led 0|1, read at adapter start) */
	/* debug: adapter register access over xbdm (xa.py reg). xbdm sets reg_addr (and
	 * reg_value to write), then reg_op = 1 read / 2 write; the thread clears reg_op
	 * when done, with reg_status 0 or a negative error */
	volatile u32 reg_op;
	volatile u32 reg_addr;
	volatile u32 reg_value;
	volatile s32 reg_status;
	volatile u32 cmd_unload; /* xbdm writes 1: tear down and XexUnloadImage ourselves */
	/* xbdm writes 1: hand the adapter over to the next build (xa.py reload). We unbind
	 * the pads, remove the hooks, stop the radio and unlink our driver, but keep the
	 * device: the next build resets it, Usbd calls our remove (on its DPC), and the
	 * adapter re-enumerates into the new driver. State becomes XA_RELEASED, node stays. */
	volatile u32 cmd_release;
};

__attribute__((used)) struct xa_status g_xa = {
	.magic = 0x58413336 /* XA36 */,
	.version = 1,
	.hold = 0, /* xa.py hold 1 turns it on */
	.no_led = 0,
};

static struct usbd_class_driver g_driver;
static struct kdpc360 g_link_dpc;
static struct xa_usb g_usb;
static struct xa_xfer g_close[4]; /* one per close step */
static u32 g_close_step;
static void *g_removing; /* the node whose removal is in progress */
static struct xa_dongle g_dongle;
static int g_adapter; /* index in adapters[] of the one being taken; set on Usbd's DPC */

/* 9199 power-off hook. All USB and radio operations remain on the driver thread. */
static struct detour d_hal_return;
static u32 (*pHalIsExecutingPowerDownDpc)(void);
static volatile u32 g_shutdown_requested;
static volatile u32 g_shutdown_callback_mask;
static volatile u32 g_shutdown_thread_quiesced;
static volatile u32 g_remote_wake_armed;
static volatile u32 g_wow_ready;
/* Dashboard/XAM startup is asynchronous: radio may be ready during the intro. */
static volatile u32 g_dashboard_ready;
static volatile u32 g_xinput_ready;
static volatile u32 g_xinput_failed;
static u64 g_xinput_last_attempt;
static u8 *g_driver_kthread;
static void prepare_remote_wake(void);

/* Power-down callbacks only publish a flag. The normal driver thread owns
 * all USB and radio operations; callback context does no I/O or waiting. */
static void request_shutdown_from_callback(u32 source)
{
	const char *reject = NULL;
	u32 pid = g_adapter >= 0 ? adapters[g_adapter].pid : 0;
	xa_log("wake: callback ENTER source=%u state=%u node=%08x gone=%u broken=%u adapter=%d pid=%04x requested=%u mask=%u\n",
	       source, g_xa.state, (u32)g_usb.node, g_usb.gone, g_usb.broken,
	       g_adapter, pid, g_shutdown_requested, g_shutdown_callback_mask);
	if (g_xa.state != XA_RUNNING)
		reject = "driver-not-running";
	else if (!g_usb.node)
		reject = "no-usb-node";
	else if (g_usb.gone)
		reject = "usb-gone";
	else if (g_usb.broken)
		reject = "usb-broken";
	else if (g_adapter < 0)
		reject = "no-adapter-index";
	else if (pid != 0x02E6)
		reject = "not-original-02e6";
	if (reject) {
		xa_log("wake: callback REJECT source=%u reason=%s\n", source, reject);
		return;
	}
	g_shutdown_callback_mask |= source;
	BARRIER();
	g_shutdown_requested = 1;
	BARRIER();
	xa_log("wake: callback ACCEPT source=%u new_mask=%u requested=%u\n",
	       source, g_shutdown_callback_mask, g_shutdown_requested);
}
BODY void XaHalPowerDownCallback(void)
{
	xa_log("wake: HalPowerDownCallback INVOKED\n");
	request_shutdown_from_callback(1);
}
BODY void XaHalXamPowerDownCallback(void)
{
	xa_log("wake: HalXamPowerDownCallback INVOKED\n");
	request_shutdown_from_callback(2);
}

static struct {
	u8 *data;
	u32 len;
} g_fw[ARRAY_SIZE(adapters)];
static volatile u32 g_driver_linked = 0;
static volatile u32 g_boot_rescan_done = 0;
static volatile u32 g_boot_rescan_busy = 0;
static volatile u32 g_boot_rescan_attempted[4] = { 0, 0, 0, 0 };

/*
 * IN buffers: each must fit one EHCI transfer descriptor (XA_USB_IN_MAX from a page
 * boundary). Usbd splits a larger IN transfer over several descriptors without an
 * alternate-next pointer, so after a short packet the controller carries on into the
 * next descriptor of the same buffer while Usbd has already completed the transfer.
 * The adapter's USB RX aggregation is off (MT_USB_DMA_CFG = 0): one frame per transfer.
 */
#define IN_WLAN_SIZE 0x4000
static u8 in_cmd_buf[XA_XFER_IN_COUNT][0x1000] __attribute__((aligned(0x1000)));
static u8 in_wlan_buf[XA_XFER_IN_COUNT][IN_WLAN_SIZE] __attribute__((aligned(0x1000)));

/* ---- class driver (Usbd DPC) ------------------------------------------------------------ */

BODY u32 XaMatchC(const u8 *ifdesc, const u8 *devdesc, struct usbd_class_driver *self)
{
	u16 vid = devdesc[8] | devdesc[9] << 8, pid = devdesc[10] | devdesc[11] << 8;
	unsigned int i;

	(void)ifdesc;
	(void)self;
	g_xa.match_calls++;
	if (vid != ADAPTER_VID)
		return 0;
	for (i = 0; i < ARRAY_SIZE(adapters) && adapters[i].pid != pid; i++)
		;
	if (i == ARRAY_SIZE(adapters))
		return 0;
	xa_log("usb: adapter %04x offered (%s)\n", pid, g_usb.node ? "busy, declined" : "taking it");
	if (g_usb.node)
		return 0;
	g_adapter = (int)i;
	BARRIER(); /* before AddDevice publishes the node the thread waits for */
	return 1;
}

/* open an endpoint into the first block of a group and share its handle with the rest */
static long open_group(void *node, struct xa_xfer *x, int count, int type, int address)
{
	long st = usbd.open_endpoint(node, type, address, EP_MAX_PACKET, 0, &x[0].c.t);

	for (int i = 1; st >= 0 && i < count; i++)
		x[i].c.t = x[0].c.t;
	return st;
}

BODY void XaAddDeviceC(void *node)
{
	struct xa_usb *u = &g_usb;
	u64 started = xa_now_ms(), stage;

	g_xa.adds++;
	xa_log("trace: AddDevice ENTER node=%08x add_count=%u adapter_index=%d\n",
	       (u32)node, g_xa.adds, g_adapter);
	g_xa.node = (u32)node;
	xa_log("usb: adding device %08x\n", (u32)node);
	usbd.add_device_complete(node, 0);

	memset(&u->ctrl, 0, sizeof(u->ctrl));
	memset(&u->bulk_out, 0, sizeof(u->bulk_out));
	memset(u->in_cmd, 0, sizeof(u->in_cmd));
	memset(u->in_wlan, 0, sizeof(u->in_wlan));
	stage = xa_now_ms();
	u->open_status[0] = usbd.open_default_endpoint(node, &u->ctrl.c);
	xa_log("trace: endpoint default open elapsed=%u result=%08x\n",
	       (u32)(xa_now_ms() - stage), (u32)u->open_status[0]);
	stage = xa_now_ms();
	u->open_status[1] = open_group(node, &u->bulk_out, 1, USBD_TYPE_BULK, XA_MT_EP_OUT);
	xa_log("trace: endpoint bulk-OUT open elapsed=%u result=%08x\n",
	       (u32)(xa_now_ms() - stage), (u32)u->open_status[1]);
	stage = xa_now_ms();
	u->open_status[2] = open_group(node, u->in_cmd, XA_XFER_IN_COUNT, USBD_TYPE_BULK, EP_IN_CMD);
	xa_log("trace: endpoint cmd-IN open elapsed=%u result=%08x\n",
	       (u32)(xa_now_ms() - stage), (u32)u->open_status[2]);
	stage = xa_now_ms();
	u->open_status[3] = open_group(node, u->in_wlan, XA_XFER_IN_COUNT, USBD_TYPE_BULK,
				       EP_IN_WLAN);
	xa_log("trace: endpoint wlan-IN open elapsed=%u result=%08x\n",
	       (u32)(xa_now_ms() - stage), (u32)u->open_status[3]);
	for (int i = 0; i < 4; i++)
		g_xa.open_status[i] = u->open_status[i];
	xa_log("usb: endpoints opened: %08x %08x %08x %08x\n", (u32)u->open_status[0],
	       (u32)u->open_status[1], (u32)u->open_status[2], (u32)u->open_status[3]);

	u->gone = 0;
	u->broken = 0;
	u->resetting = 0;
	u->generation++;
	BARRIER();
	u->node = node;
	xa_log("trace: AddDevice EXIT elapsed=%u ms gone=%u broken=%u generation=%u\n",
	       (u32)(xa_now_ms() - started), u->gone, u->broken, u->generation);
	/* with no firmware at all the adapter stays unused: keep that the state xa.py shows */
	if (g_xa.state != XA_NO_FIRMWARE)
		g_xa.state = XA_ADDED;
}

/* closes the endpoints one by one, then the default endpoint, then reports the removal
 * done, as the kernel's own drivers do. A close is asynchronous (Usbd links the block
 * into the controller's close list) and its completion continues here through
 * XaCloseDone, sometimes from inside the close call itself. So each step has its own
 * block: Usbd may still be unlinking the previous one when its callback runs. */
static void close_next(void *node)
{
	struct xa_usb *u = &g_usb;

	for (;;) {
		u32 step = g_close_step++;
		struct xa_xfer *c;

		if (step < 3) {
			static const int order[3] = { 3, 2, 1 }; /* wlan, cmd, out */
			int which = order[step];
			struct xa_xfer *x = which == 3 ? &u->in_wlan[0] : which == 2 ? &u->in_cmd[0]
										   : &u->bulk_out;

			if (u->open_status[which] < 0)
				continue;
			c = &g_close[step];
			memset(c, 0, sizeof(*c));
			c->c.t.saved_endpoint = x->c.t.endpoint;
			c->c.t.callback = (void *)XaCloseDone;
			xa_log("usb: closing endpoint %d\n", which);
			usbd.queue_close_endpoint(node, c);
			return;
		}
		if (step == 3) {
			if (u->open_status[0] < 0)
				continue;
			c = &g_close[step];
			memset(c, 0, sizeof(*c));
			c->c.t.saved_endpoint = u->ctrl.c.t.endpoint;
			c->c.t.callback = (void *)XaCloseDone;
			xa_log("usb: closing the default endpoint\n");
			usbd.queue_close_default_endpoint(node, c);
			return;
		}
		g_xa.removes++;
		g_xa.state = XA_REMOVED;
		g_removing = NULL;
		xa_log("usb: device %08x removed\n", (u32)node);
		usbd.remove_device_complete(node);
		return;
	}
}

BODY long XaCloseDoneC(struct usbd_transfer *t, long status)
{
	xa_log("usb: close %d done (status %08x)\n", (int)((struct xa_xfer *)t - g_close),
	       (u32)status);
	if (g_xa.hold)
		xa_log("usb: holding before the next removal step\n");
	else
		close_next(g_removing);
	return 0;
}

/* xa.py step: the next held removal step, on Usbd's DPC */
static void step_removal(void *arg)
{
	(void)arg;
	if (g_removing)
		close_next(g_removing);
	else
		xa_log("usb: no removal in progress\n");
}

BODY void XaRemoveDeviceC(void *node)
{
	if (node != g_usb.node) {
		usbd.remove_device_complete(node);
		return;
	}
	xa_log("usb: device %08x is going away\n", (u32)node);
	g_usb.gone = 1;
	BARRIER();
	g_usb.node = 0;
	g_close_step = 0;
	g_removing = node;
	if (g_xa.hold)
		xa_log("usb: holding the removal (xa.py step runs each step)\n");
	else
		close_next(node);
}

BODY void XaLinkDpcC(struct kdpc360 *dpc, void *context, void *arg1, void *arg2)
{
	struct usbd_class_driver *head = (struct usbd_class_driver *)K_DRIVER_LIST;

	(void)dpc, (void)context, (void)arg1, (void)arg2;
	g_driver.flink = head->flink;
	g_driver.blink = head;
	BARRIER(); /* the entry is complete before Usbd can reach it */
	head->flink->blink = &g_driver;
	head->flink = &g_driver;
	BARRIER();
	g_driver_linked = 1;
	g_xa.state = XA_WAITING;
}


/* 9199 boot-device recovery.
 *
 * The four published root-hub contexts are at allocation offsets 24e8, 2594,
 * 2360, and 2424. Hubs 0/2 share a 96-entry, 16-byte port-record pool at
 * pool+32d0 and free-list head at pool+4bd0. Hubs 1/3 share pool+38d0 and
 * head at pool+4bd4.
 *
 * The separate 16-entry, 120-byte USB device-object pool is at 8017bdb0, with
 * its free-list head at 8014dad4 and link at node+4. The USB address table at
 * 8014db40 maps assigned addresses to those device nodes.
 *
 * 9199's normal port-status poller builds (change_mask, connected_mask) and
 * calls the root-hub event handler at 800cec10. That handler updates hub+105
 * and calls MarkPort/AddPort with the root node and port index. Replaying that
 * native path is safer than manually editing the port-record lists.
 */

/* DCC0 holds root-hub device-node objects at pool+0x28C0+i*644.
 * DCD0, which this code reads, holds the root-hub contexts registered
 * by D6490. Each context points to its controller object through +116. */
static const u32 usbd_hub_context_offsets[4] = {
	0x24e8, 0x2594, 0x2360, 0x2424
};
static const u32 usbd_hub_record_offsets[4] = {
	0x32d0, 0x38d0, 0x32d0, 0x38d0
};
static const u32 usbd_hub_free_head_offsets[4] = {
	0x4bd0, 0x4bd4, 0x4bd0, 0x4bd4
};
static const u32 usbd_hub_controller_offsets[4] = {
	0x2200, 0x2240, 0x2000, 0x2100
};
static const u32 usbd_hub_mmio_bases[4] = {
	0x7fea3000, 0x7fea5000, 0x7fea2000, 0x7fea4000
};
static const u8 usbd_hub_port_counts[4] = { 4, 5, 4, 5 };
/* The first USB controller's poller uses port register 17; the second
 * controller's poller uses register 21. Both call the same port-event handler. */
static const u32 usbd_hub_port_reg_indices[4] = { 17, 17, 21, 21 };

static int usbd_record_index(u32 p, u32 base, u32 *index)
{
	u32 offset;

	if (p < base)
		return 0;
	offset = p - base;
	if (offset >= K_USBD_RECORD_COUNT * K_USBD_RECORD_SIZE ||
	    (offset & (K_USBD_RECORD_SIZE - 1)))
		return 0;
	*index = offset / K_USBD_RECORD_SIZE;
	return 1;
}

static int usbd_mask_test(const u32 mask[3], u32 index)
{
	return (mask[index >> 5] & (1u << (index & 31))) != 0;
}

static void usbd_mask_set(u32 mask[3], u32 index)
{
	mask[index >> 5] |= 1u << (index & 31);
}

/* Walk one sibling chain and every nested hub's child chain. Ownership is
 * shared by both roots in a controller pair, so aliases across either tree
 * are rejected. direct_mask records only immediate children of this root. */
/* Walk the kernel's singly-linked free list, validating each record before following it. */
static int usbd_validate_free_list(u32 base, u32 head_pointer,
                                   const u32 reserved_mask[3],
                                   u32 free_mask[3], u32 *free_count)
{
	u32 p = *(volatile u32 *)head_pointer;
	u32 count = 0;

	free_mask[0] = free_mask[1] = free_mask[2] = 0;
	while (p) {
		u32 index;

		if (count++ >= K_USBD_RECORD_COUNT ||
		    !usbd_record_index(p, base, &index) ||
		    usbd_mask_test(reserved_mask, index) ||
		    usbd_mask_test(free_mask, index))
			return 0;
		usbd_mask_set(free_mask, index);
		p = *(volatile u32 *)p;
	}
	*free_count = count;
	return 1;
}

static int usbd_validate_record_chain(u32 base, u32 head, u32 parent_index,
				      u32 hub_index, const u32 free_mask[3],
				      const u32 reserved_mask[3], u32 owned_mask[3],
				      u32 direct_mask[3], u32 depth)
{
	u32 count = 0;

	if (depth > 8)
		return 0;
	while (head != 0xff) {
		u32 record;
		u8 flags, type;

		if (head >= K_USBD_RECORD_COUNT || count++ >= K_USBD_RECORD_COUNT ||
		    usbd_mask_test(owned_mask, head) ||
		    usbd_mask_test(free_mask, head) ||
		    usbd_mask_test(reserved_mask, head))
			return 0;
		usbd_mask_set(owned_mask, head);
		if (direct_mask)
			usbd_mask_set(direct_mask, head);
		record = base + head * K_USBD_RECORD_SIZE;
		flags = *(volatile u8 *)(record + 8);
		/* Bit 7 is the kernel's removal-in-progress marker. */
		if ((flags & 0x80) || (flags & 3) != hub_index ||
		    *(volatile u8 *)(record + 13) != parent_index)
			return 0;
		type = *(volatile u8 *)(record + 11) & 7;
		if (type == 3 &&
		    !usbd_validate_record_chain(base,
						*(volatile u8 *)(record + 14),
						head, hub_index, free_mask,
						reserved_mask, owned_mask, 0,
						depth + 1))
			return 0;
		head = *(volatile u8 *)(record + 15);
	}
	return 1;
}

static int usbd_validate_root_chain(u32 base, u32 root, u32 root_index,
				    u32 hub_index, const u32 free_mask[3],
				    const u32 reserved_mask[3], u32 owned_mask[3],
				    u32 chain_mask[3])
{
	chain_mask[0] = chain_mask[1] = chain_mask[2] = 0;
	return usbd_validate_record_chain(base, *(volatile u8 *)(root + 14),
					  root_index, hub_index, free_mask,
					  reserved_mask, owned_mask, chain_mask, 0);
}

/* Resolve claimed devices from the root port records themselves. Each
 * direct root record stores the USB address at +10; the retail 9199
 * UsbdGetDeviceNode path indexes the address table with that byte. Treat the
 * table value only as an opaque occupied/free marker: this scan never
 * dereferences device-node pointers or inspects the separate node free list.
 * The no-match path at CD7B4 calls CED00, whose failure cleanup clears the
 * entry at CEE24. */
static int usbd_root_record_port_masks(u32 base, u32 hub_index, u32 port_count,
				       const u32 root_chain_mask[3],
				       u32 remembered_mask, u32 *recorded_out,
				       u32 *mapped_out)
{
	u32 recorded_mask = 0, mapped_mask = 0;

	for (u32 index = 0; index < K_USBD_RECORD_COUNT; index++) {
		u32 record, port, address, device;
		u8 flags;

		if (!usbd_mask_test(root_chain_mask, index))
			continue;
		record = base + index * K_USBD_RECORD_SIZE;
		flags = *(volatile u8 *)(record + 8);
		if ((flags & 3) != hub_index)
			return 0;
		port = (flags >> 2) & 7;
		if (port >= port_count || (recorded_mask & (1u << port)))
			return 0;
		recorded_mask |= 1u << port;

		/* The native event handler calls MarkPort only when this remembered
		 * connection bit is set. Otherwise it only calls AddPort, which would
		 * duplicate an already-linked record. Refuse inconsistent snapshots. */
		if (!(remembered_mask & (1u << port)))
			return 0;

		address = *(volatile u8 *)(record + 10);
		if (address >= K_USBD_ADDRESS_COUNT)
			return 0;
		device = *(volatile u32 *)(K_USBD_ADDRESS_TABLE + address * 4);
		if (device)
			mapped_mask |= 1u << port;
	}
	*recorded_out = recorded_mask;
	*mapped_out = mapped_mask;
	return 1;
}

static u32 usbd_read_port_status(u32 address)
{
	u32 value;

	/* Match the kernel's lwbrx of the little-endian EHCI PORTSC register. */
	__asm__ volatile("lwbrx %0,0,%1" : "=r"(value) : "r"(address) : "memory");
	return value;
}

/* The boot rescan records only ports that were connected but had no
 * Usbd address mapping. On this run, AddDevice for the 02e6 adapter followed one unique candidate. Use that recorded port only when it is
 * unambiguous; never infer a port from the USB address table's opaque values. */
static int usbd_find_adapter_port(u32 *hub_out, u32 *port_out, u32 *address_out)
{
	u32 found = 0, found_hub = 0, found_port = 0;
	u32 pool = *(volatile u32 *)K_USBD_ROOT_HUB_POOL;

	if (g_adapter != 1 || !g_xa.adds ||
	    pool < 0xe0000000 ||
	    pool > 0xffffffff - K_USBD_ROOT_HUB_POOL_SIZE || (pool & 15))
		return 0;

	for (u32 c = 0; c < 4; c++) {
		u32 mask = g_boot_rescan_attempted[c];

		for (u32 port = 0; port < usbd_hub_port_counts[c]; port++) {
			if (!(mask & (1u << port)))
				continue;
			if (found)
				return 0;
			found = 1;
			found_hub = c;
			found_port = port;
		}
	}
	if (!found)
		return 0;

	{
		u32 hub = *(volatile u32 *)(K_USBD_ROOT_HUB_TABLE + found_hub * 4);
		u32 port_registers;

		if (hub != pool + usbd_hub_context_offsets[found_hub] ||
		    *(volatile u32 *)(hub + 48) || *(volatile u32 *)(hub + 76) ||
		    *(volatile u32 *)(hub + 64) != pool + usbd_hub_record_offsets[found_hub] ||
		    *(volatile u32 *)(hub + 68) != pool + usbd_hub_free_head_offsets[found_hub] ||
		    *(volatile u32 *)(hub + 116) != pool + usbd_hub_controller_offsets[found_hub] ||
		    *(volatile u8 *)(hub + 106) != found_hub ||
		    *(volatile u8 *)(hub + 104) != usbd_hub_port_counts[found_hub])
			return 0;
		port_registers = *(volatile u32 *)(hub + 112);
		if (port_registers < usbd_hub_mmio_bases[found_hub] ||
		    port_registers >= usbd_hub_mmio_bases[found_hub] + 0x100 ||
		    (port_registers & 3))
			return 0;
		*hub_out = found_hub;
		*port_out = found_port;
		*address_out = port_registers +
			(usbd_hub_port_reg_indices[found_hub] + found_port) * 4;
	}
	return 1;
}

/* EHCI PORTSC is little-endian on the Xenon MMIO window. */
static void usbd_write_port_status(u32 address, u32 value)
{
	__asm__ volatile("stwbrx %0,0,%1" :: "r"(value), "r"(address) : "memory");
}

/* Put only the adapter's verified EHCI root port into suspend after the
 * device has accepted DEVICE_REMOTE_WAKEUP. PORTSC change bits are W1C, so
 * deliberately write zero to them rather than echoing the read value. */
static int usbd_suspend_adapter_port(void)
{
	u32 hub, port, address, status, value;

	if (!usbd_find_adapter_port(&hub, &port, &address)) {
		xa_log("wake: could not map adapter node %08x to a stable 9199 root port\n",
		       (u32)g_usb.node);
		return -1;
	}
	if (hub >= 2) {
		xa_log("wake: adapter is on OHCI root hub %u port %u; EHCI suspend path not used\n",
		       hub, port);
		return -1;
	}

	status = usbd_read_port_status(address);
	xa_log("wake: adapter EHCI port hub=%u port=%u PORTSC=%08x\n", hub, port, status);
	if (!(status & 0x00000001) || !(status & 0x00000004) ||
	    (status & 0x00002000) || (status & 0x00000040) ||
	    (status & 0x00000100)) {
		xa_log("wake: adapter EHCI port not safely suspendable (PORTSC=%08x)\n",
		       status);
		return -1;
	}
	if (status & 0x00000080) {
		xa_log("wake: adapter EHCI port already suspended (PORTSC=%08x)\n", status);
		return 0;
	}

	/* Preserve only stable writable controls: enable, power, owner and wake enables.
	 * Do not replay CSC/PEC/OCC W1C bits or transient reset/resume controls. */
	value = status & (0x00000004 | 0x00001000 | 0x00002000 | 0x00700000);
	value |= 0x00000080; /* PORTSC.Suspend */
	usbd_write_port_status(address, value);

	for (u32 ms = 0; ms < 100; ms++) {
		status = usbd_read_port_status(address);
		if (status & 0x00000080) {
			xa_log("wake: adapter EHCI port suspended (PORTSC=%08x)\n", status);
			xa_sleep_ms(10);
			return 0;
		}
		xa_sleep_ms(1);
	}
	xa_log("wake: adapter EHCI port did not enter suspend (PORTSC=%08x)\n", status);
	return -1;
}

static int usbd_port_change_pending(u32 hub_index, u32 status)
{
	/* The two retail controller families expose CSC in different bits. */
	if (hub_index < 2)
		return (status & 0x00000002) != 0;
	return (status & 0x001f0000) != 0;
}

static void rescan_boot_ports(void *arg)
{
	u32 queued = 0, hubs = 0, busy = 0;
	u32 pool = *(volatile u32 *)K_USBD_ROOT_HUB_POOL;

	(void)arg;
	if (pool < 0xe0000000 ||
	    pool > 0xffffffff - K_USBD_ROOT_HUB_POOL_SIZE ||
	    (pool & 15)) {
		xa_log("usb: 9199 root-hub pool invalid %08x; rescan skipped\n", pool);
		goto done;
	}
	/* The address table is global. Wait until all four root contexts are
	 * idle before inspecting the shared device-object free list/table or
	 * synthesising any port event. */
	for (u32 c = 0; c < 4; c++) {
		u32 hub = *(volatile u32 *)(K_USBD_ROOT_HUB_TABLE + c * 4);
		if (hub != pool + usbd_hub_context_offsets[c]) {
			xa_log("usb: root hub %u unavailable; boot rescan deferred\n", c);
			busy = 1;
			goto done;
		}
		if (*(volatile u32 *)(hub + 48) || *(volatile u32 *)(hub + 76)) {
			xa_log("usb: root hub %u enumeration busy; boot rescan deferred\n", c);
			busy = 1;
			goto done;
		}
	}

	for (u32 c = 0; c < 4; c++) {
		u32 hub = *(volatile u32 *)(K_USBD_ROOT_HUB_TABLE + c * 4);
		u32 base, head_pointer, root, root_index, port_count;
		u32 port_registers, controller, free_count, free_mask[3];
		u32 recorded_mask, mapped_mask, connected_mask = 0, candidate_mask;
		u32 status_change = 0;
		u32 other_hub_index, other_hub, other_root, other_root_index;
		u32 reserved_mask[3] = { 0, 0, 0 };
		u32 owned_mask[3] = { 0, 0, 0 };
		u32 root_chain_mask[3] = { 0, 0, 0 };
		u32 other_chain_mask[3] = { 0, 0, 0 };

		if (!hub) {
			busy = 1;
			continue;
		}
		if (hub != pool + usbd_hub_context_offsets[c]) {
			xa_log("usb: hub %u context %08x expected %08x; skipped\n",
			       c, hub, pool + usbd_hub_context_offsets[c]);
			continue;
		}
		base = *(volatile u32 *)(hub + 64);
		head_pointer = *(volatile u32 *)(hub + 68);
		root = *(volatile u32 *)(hub + 72);
		port_count = *(volatile u8 *)(hub + 104);
		port_registers = *(volatile u32 *)(hub + 112);
		controller = *(volatile u32 *)(hub + 116);
		if (base != pool + usbd_hub_record_offsets[c] ||
		    head_pointer != pool + usbd_hub_free_head_offsets[c] ||
		    controller != pool + usbd_hub_controller_offsets[c] ||
		    *(volatile u8 *)(hub + 106) != c ||
		    port_count != usbd_hub_port_counts[c] ||
		    port_registers < usbd_hub_mmio_bases[c] ||
		    port_registers >= usbd_hub_mmio_bases[c] + 0x100 ||
		    (port_registers & 3) ||
		    !usbd_record_index(root, base, &root_index) ||
		    ((*(volatile u8 *)(root + 8)) & 3) != c) {
			xa_log("usb: hub %u 9199 layout mismatch; skipped\n", c);
			continue;
		}

		/* The two root hubs in a pair share one record/free-list pool. Reserve
		 * both root-node records before trusting or traversing that pool. */
		other_hub_index = c ^ 2;
		other_hub = *(volatile u32 *)(K_USBD_ROOT_HUB_TABLE + other_hub_index * 4);
		if (!other_hub) {
			busy = 1;
			continue;
		}
		if (other_hub != pool + usbd_hub_context_offsets[other_hub_index] ||
		    *(volatile u32 *)(other_hub + 64) != base ||
		    *(volatile u32 *)(other_hub + 68) != head_pointer ||
		    *(volatile u8 *)(other_hub + 106) != other_hub_index) {
			xa_log("usb: hub %u paired root context invalid; skipped\n", c);
			continue;
		}
		other_root = *(volatile u32 *)(other_hub + 72);
		if (!usbd_record_index(other_root, base, &other_root_index) ||
		    other_root_index == root_index ||
		    ((*(volatile u8 *)(other_root + 8)) & 3) != other_hub_index) {
			xa_log("usb: hub %u paired root node invalid; skipped\n", c);
			continue;
		}
		usbd_mask_set(reserved_mask, root_index);
		usbd_mask_set(reserved_mask, other_root_index);

		/* The paired controller context shares the same record pool; neither
		 * half of the pair may have a live state-machine queue. */
		if (*(volatile u32 *)(other_hub + 48) || *(volatile u32 *)(other_hub + 76)) {
			xa_log("usb: hub %u paired enumeration busy; retry later\n", c);
			busy = 1;
			continue;
		}

		/* Do not synthesize an event while the kernel is already enumerating. */
		if (*(volatile u32 *)(hub + 48) || *(volatile u32 *)(hub + 76)) {
			xa_log("usb: hub %u enumeration busy; retry later\n", c);
			busy = 1;
			continue;
		}
		if (!usbd_validate_free_list(base, head_pointer, reserved_mask,
					     free_mask, &free_count) ||
		    !usbd_validate_root_chain(base, root, root_index, c,
					      free_mask, reserved_mask, owned_mask,
					      root_chain_mask) ||
		    !usbd_validate_root_chain(base, other_root, other_root_index,
					      other_hub_index, free_mask, reserved_mask,
					      owned_mask, other_chain_mask)) {
			xa_log("usb: hub %u record/free-list validation failed; skipped\n", c);
			continue;
		}
		/* Every record must be accounted for exactly once: reserved root,
		 * free-list member, or owned by one root/nested-hub chain. */
		{
			int complete = 1;
			for (u32 i = 0; i < K_USBD_RECORD_COUNT; i++) {
				u32 memberships = usbd_mask_test(reserved_mask, i) +
					usbd_mask_test(free_mask, i) +
					usbd_mask_test(owned_mask, i);
				if (memberships != 1) {
					complete = 0;
					break;
				}
			}
			if (!complete) {
				xa_log("usb: hub %u record pool has unowned/overlapping entries; skipped\n", c);
				continue;
			}
		}

		if (!usbd_root_record_port_masks(base, c, port_count, root_chain_mask,
						 *(volatile u8 *)(hub + 105), &recorded_mask,
						 &mapped_mask)) {
			xa_log("usb: hub %u root-port address map inconsistent; skipped\n", c);
			continue;
		}

		for (u32 port = 0; port < port_count; port++) {
			u32 address = port_registers + (usbd_hub_port_reg_indices[c] + port) * 4;
			u32 status = usbd_read_port_status(address);

			/* Never acknowledge a hardware change from the recovery scan. Let the
			 * retail poller consume it, then retry after the hub is stable. */
			if (usbd_port_change_pending(c, status)) {
				status_change = 1;
				continue;
			}
			if (status & 1)
				connected_mask |= 1u << port;
		}
		if (status_change)
			busy = 1;
		candidate_mask = connected_mask & ~mapped_mask &
			   ~g_boot_rescan_attempted[c];
		{
			u32 needed = 0;
			for (u32 port = 0; port < port_count; port++)
				if (candidate_mask & (1u << port))
					needed++;
			if (needed > free_count) {
				xa_log("usb: hub %u needs %u records but only %u are free; skipped\n",
				       c, needed, free_count);
				continue;
			}
		}

		xa_log("usb: hub %u connected=%02x mapped=%02x candidates=%02x state=%02x\n",
		       c, connected_mask, mapped_mask, candidate_mask,
		       *(volatile u8 *)(hub + 105));
		if (candidate_mask) {
			u32 args[9] = { hub, candidate_mask, candidate_mask, 0, 0, 0, 0, 0, 0 };

			/* Native 9199 root-hub event path: change mask + connected mask. */
			xa_kcall9(args, (void *)K_USBD_PORT_EVENT);
			g_boot_rescan_attempted[c] |= candidate_mask;
			BARRIER();
			queued++;
			xa_log("usb: queued native root-hub event hub %u mask %02x\n",
			       c, candidate_mask);
		}
		hubs++;
	}
	xa_log("usb: boot rescan queued %u native event(s) across %u hub(s)\n",
	       queued, hubs);

done:
	g_boot_rescan_busy = busy;
	BARRIER();
	g_boot_rescan_done = 1;
}

/* ---- controllers --------------------------------------------------------------------------- */

static struct xa_pad *pad_for(struct gip_client *gc)
{
	return gc->user;
}

static void pad_ready(struct gip_client *gc)
{
	for (int i = 0; i < 4; i++) {
		struct xa_pad *p = &g_xa.pads[i];

		if (p->connected)
			continue;
		memset(p, 0, sizeof(*p));
		p->wcid = gc->xc->wcid;
		p->connected = 1;
		gc->user = p;
		xa_log("pad %d: ready (client %d)\n", i, gc->xc->wcid);
		if (g_xinput_ready)
			xa_xinput_bind(i);
		return;
	}
	xa_log("pad: client %d ready, but all 4 pads are taken\n", gc->xc->wcid);
}

static void pad_input(struct gip_client *gc, const struct gip_gamepad_state *s)
{
	struct xa_pad *p = pad_for(gc);
	bool changed;

	if (!p)
		return;
	changed = p->buttons != s->buttons || p->guide != s->guide;
	p->buttons = s->buttons;
	p->guide = s->guide;
	p->trigger_left = s->trigger_left;
	p->trigger_right = s->trigger_right;
	p->stick_left_x = s->stick_left_x;
	p->stick_left_y = s->stick_left_y;
	p->stick_right_x = s->stick_right_x;
	p->stick_right_y = s->stick_right_y;
	p->packets++;

	xa_xinput_update((int)(p - g_xa.pads), s);

	if (changed)
		xa_log("pad %d: buttons %04x%s\n", (int)(p - g_xa.pads), s->buttons,
		       s->guide ? " Guide" : "");
}

static void pad_gone(struct gip_client *gc)
{
	struct xa_pad *p = pad_for(gc);

	if (p) {
		xa_log("pad %d: off\n", (int)(p - g_xa.pads));
		if (g_xinput_ready)
			xa_xinput_unbind((int)(p - g_xa.pads));
		p->connected = 0;
		gc->user = NULL;
	}
}

static const struct gip_ops pad_ops = {
	.ready = pad_ready,
	.input = pad_input,
	.gone = pad_gone,
};

static void client_added(struct xa_client *client)
{
	client->priv = gip_client_new(client, &pad_ops, NULL);
}

static void client_removed(struct xa_client *client)
{
	struct gip_client *gc = client->priv;

	if (gc && gc->user)
		pad_gone(gc);
	gip_client_free(gc);
	client->priv = NULL;
}

static void client_data(struct xa_client *client, const u8 *data, int len)
{
	if (client->priv)
		gip_rx(client->priv, data, len);
}

static const struct xa_dongle_ops dongle_ops = {
	.client_added = client_added,
	.client_removed = client_removed,
	.client_data = client_data,
};

/* ---- driver thread ------------------------------------------------------------------------- */

/* the firmware at path, or NULL (*status: why) */
static u8 *load_firmware_at(const char *path, u32 *len, NTSTATUS *status)
{
	ANSI_STRING name = { (u16)strlen(path), (u16)(strlen(path) + 1), (char *)path };
	OBJECT_ATTRIBUTES attrs = { 0, &name, OBJ_CASE_INSENSITIVE };
	IO_STATUS_BLOCK io;
	HANDLE file;
	NTSTATUS st;
	u8 *buf;
	u32 total = 0;

	/* GENERIC_READ | SYNCHRONIZE, FILE_SHARE_READ, FILE_OPEN,
	 * FILE_SYNCHRONOUS_IO_NONALERT | FILE_NON_DIRECTORY_FILE. The create options are the
	 * ninth argument: called directly, the kernel read them from a stack slot clang code
	 * leaves stale, and FILE_DELETE_ON_CLOSE in there deleted the firmware once read. */
	const u32 args[9] = { (u32)&file, 0x80100000, (u32)&attrs, (u32)&io, 0, 0x80, 1, 1, 0x60 };

	st = xa_kcall9(args, (void *)NtCreateFile);
	*status = st;
	if ((s32)st < 0)
		return NULL;
	buf = malloc(FIRMWARE_MAX);
	while (buf && total < FIRMWARE_MAX) {
		int64_t offset = total;

		st = NtReadFile(file, 0, 0, 0, &io, buf + total, FIRMWARE_MAX - total, &offset);
		if ((s32)st < 0 || !io.Information)
			break;
		total += io.Information;
	}
	NtClose(file);
	*len = total;
	xa_log("xa: firmware %u bytes from %s\n", total, path);
	return buf;
}

/* appends s to the path at out (n: its length so far); the new length, or -1 if too long */
static int path_append(char *out, int n, const char *s)
{
	while (*s) {
		if (n >= FIRMWARE_PATH_MAX - 1)
			return -1;
		out[n++] = *s++;
	}
	out[n] = 0;
	return n;
}

/* the folder xa.xex was loaded from, with a trailing backslash, from our loader entry. Only a
 * \Device\ path inside an entry that really describes this image is trusted; 0 = unknown. */
static int module_dir(char *out)
{
	const struct ldr_entry *e = (const struct ldr_entry *)g_self;
	int n, slash = -1;

	if (!e || !e->full_name || (u8 *)&g_xa < e->image_base ||
	    (u8 *)&g_xa >= e->image_base + e->image_size)
		return 0;
	n = e->full_name_length / 2;
	if (n < 9 || n >= FIRMWARE_PATH_MAX)
		return 0;
	for (int i = 0; i < n; i++) {
		if (e->full_name[i] > 0x7e || e->full_name[i] < 0x20)
			return 0;
		out[i] = (char)e->full_name[i];
		if (out[i] == '\\')
			slash = i;
	}
	out[n] = 0;
	if (memcmp(out, "\\Device\\", 8) || slash < 0)
		return 0;
	out[slash + 1] = 0;
	return slash + 1;
}

/* the firmware named name from the first place that has it; NULL if none does. The places
 * tried are logged the first time only, as the boot retries call this every second. */
static u8 *load_firmware(const char *name, u32 *len, bool *logged_once)
{
	bool logged = *logged_once;
	char path[FIRMWARE_PATH_MAX];
	NTSTATUS st;
	u8 *fw;
	int n;

	n = module_dir(path);
	if (n > 0 && path_append(path, n, name) > 0) {
		if ((fw = load_firmware_at(path, len, &st)))
			return fw;
		if (!logged)
			xa_log("xa: no firmware at %s (%08x)\n", path, (u32)st);
	} else if (!logged) {
		xa_log("xa: own path unknown, trying the default folders\n");
	}
	for (unsigned int i = 0; i < ARRAY_SIZE(firmware_roots); i++) {
		n = path_append(path, 0, firmware_roots[i]);
		if (n < 0 || (n = path_append(path, n, FIRMWARE_DIR)) < 0 ||
		    path_append(path, n, name) < 0)
			continue;
		if ((fw = load_firmware_at(path, len, &st)))
			return fw;
		g_xa.last_error = st;
		if (!logged)
			xa_log("xa: no firmware at %s (%08x)\n", path, (u32)st);
	}
	*logged_once = true;
	return NULL;
}

/* loads every adapter's firmware not loaded yet; the number of adapters that have one */
static int load_all_firmware(void)
{
	static bool logged[ARRAY_SIZE(adapters)];
	int have = 0;

	for (unsigned int i = 0; i < ARRAY_SIZE(adapters); i++) {
		if (!g_fw[i].data) {
			u32 len = 0;
			u8 *fw = load_firmware(adapters[i].firmware, &len, &logged[i]);

			if (fw && len >= 1024) {
				g_fw[i].data = fw;
				g_fw[i].len = len;
			}
		}
		have += g_fw[i].data != NULL;
	}
	return have;
}

/* ---- log file ------------------------------------------------------------------------------
 * For consoles without a network: the log ring is copied to xa_log.txt next to xa.xex
 * (else Apps\xadapter on a drive), rewritten whole whenever it has grown. Only the driver
 * thread calls this. */
#define LOG_FILE "xa_log.txt"
#define LOG_PERIOD_MS 2000

static bool write_log_at(const char *path, const u8 *text, u32 len)
{
	ANSI_STRING name = { (u16)strlen(path), (u16)(strlen(path) + 1), (char *)path };
	OBJECT_ATTRIBUTES attrs = { 0, &name, OBJ_CASE_INSENSITIVE };
	IO_STATUS_BLOCK io;
	HANDLE file;
	NTSTATUS st;
	int64_t offset = 0;

	/* GENERIC_WRITE | SYNCHRONIZE, FILE_SHARE_READ, FILE_OVERWRITE_IF,
	 * FILE_SYNCHRONOUS_IO_NONALERT | FILE_NON_DIRECTORY_FILE (see load_firmware_at for
	 * why this goes through xa_kcall9) */
	const u32 args[9] = { (u32)&file, 0x40100000, (u32)&attrs, (u32)&io, 0, 0x80, 1, 5, 0x60 };

	st = xa_kcall9(args, (void *)NtCreateFile);
	if ((s32)st < 0)
		return false;
	st = NtWriteFile(file, 0, 0, 0, &io, (void *)text, len, &offset);
	NtClose(file);
	return (s32)st >= 0;
}

static void flush_log(bool now)
{
	static u32 saved;
	static u64 last;
	u32 written = xa_log_ring.written, size = sizeof(xa_log_ring.text);
	u32 len = written < size ? written : size;
	char path[FIRMWARE_PATH_MAX];
	bool ok = false;
	u64 t = xa_now_ms();
	u8 *copy;
	int n;

	if (written == saved || (!now && t - last < LOG_PERIOD_MS))
		return;
	last = t;
	copy = malloc(len);
	if (!copy)
		return;
	for (u32 i = 0; i < len; i++) /* oldest first */
		copy[i] = (u8)xa_log_ring.text[(written - len + i) % size];

	n = module_dir(path);
	if (n > 0 && path_append(path, n, LOG_FILE) > 0)
		ok = write_log_at(path, copy, len);
	for (unsigned int i = 0; !ok && i < ARRAY_SIZE(firmware_roots); i++) {
		n = path_append(path, 0, firmware_roots[i]);
		if (n < 0 || (n = path_append(path, n, FIRMWARE_DIR)) < 0 ||
		    path_append(path, n, LOG_FILE) < 0)
			continue;
		ok = write_log_at(path, copy, len);
	}
	free(copy);
	if (ok)
		saved = written;
}

void xa_flush_log(void);
void xa_flush_log(void)
{
	flush_log(true);
}

/* xbdm commands, checked wherever the thread waits */
static void wait_ms(unsigned int ms);

/* unlink our class driver from the Usbd list; runs on Usbd's DPC (xa_usbd_run) */
static void unlink_driver(void *arg)
{
	struct usbd_class_driver *d = &g_driver;

	(void)arg;
	((struct usbd_class_driver *)d->blink)->flink = d->flink;
	((struct usbd_class_driver *)d->flink)->blink = d->blink;
	BARRIER();
}

/* Tear down and unload ourselves so a new build can be loaded without a reboot. Runs on
 * the driver thread; XexUnloadImageAndExitThread frees the image and exits this thread
 * atomically. Order matters: stop touching the device, remove the hooks (quiesced),
 * unlink the class driver, release the adapter, then unload. */
static void do_unload(void)
{
	xa_log("xa: unloading\n");
	xa_usb_out_async(0);
	g_usb.gone = 1; /* stop IN re-queue; in-flight transfers finish with done */
	BARRIER();
	xa_xinput_shutdown();        /* removes the kernel/XAM hooks after a quiesce */
	xa_sleep_ms(150);
	detour_remove(&d_hal_return);
	xa_usbd_run(unlink_driver, NULL);
	wait_ms(50);
	if (g_usb.node)              /* re-enumerate the adapter so it isn't left claimed by us */
		xa_usbd_reset(NULL, g_usb.node);
	wait_ms(300);                /* let the reset cancel/complete our transfers */
	if (!g_self)
		XexGetModuleHandle(XA_NAME, &g_self);
	if (pXexUnloadAndExit && g_self) {
		xa_log("xa: bye\n");
		pXexUnloadAndExit(g_self); /* frees us and exits this thread; never returns */
	}
	xa_log("xa: cannot self-unload (handle %08x, fn %08x)\n", (u32)g_self, (u32)pXexUnloadAndExit);
	for (;;)
		wait_ms(1000);
}

static volatile int g_release; /* cmd_release seen: the main loop hands over */

/* hand the adapter to the next build (cmd_release): see struct xa_status. Runs on the
 * driver thread at the top of its loop, after the radio is stopped; never returns. */
static void do_release(void)
{
	xa_log("xa: releasing the adapter (node %08x) to the next build\n", (u32)g_usb.node);
	xa_xinput_release();         /* pads unbound in XAM, then the hooks removed */
	xa_sleep_ms(150);
	detour_remove(&d_hal_return);
	xa_usbd_run(unlink_driver, NULL);
	wait_ms(50);
	g_usb.gone = 1;              /* stop IN re-queue; the next build's reset removes us */
	BARRIER();
	g_xa.state = XA_RELEASED;
	xa_log("xa: released\n");
	for (;;)
		xa_sleep_ms(1000);
}

static void service_commands(void)
{
	u32 node = g_xa.cmd_reset_node;

	if (g_shutdown_requested)
		return;

	if (g_xa.cmd_release) {
		g_xa.cmd_release = 0;
		g_release = 1;
	}

	if (g_xa.cmd_unload) {
		g_xa.cmd_unload = 0;
		do_unload();
		return;
	}

	if (node) {
		g_xa.cmd_reset_node = 0;
		xa_log("xa: re-enumerating device %08x\n", node);
		if ((void *)node == g_usb.node)
			xa_usb_reset(&g_usb);
		else
			xa_usbd_reset(NULL, (void *)node);
	}
	if (g_xa.reg_op) {
		u32 op = g_xa.reg_op, addr = g_xa.reg_addr, val = g_xa.reg_value;

		if (!g_usb.node || g_usb.gone) {
			g_xa.reg_status = -XA_ENODEV;
		} else if (op == 1) {
			g_xa.reg_status = xa_mt_peek(&g_dongle.mt, addr, &val);
			g_xa.reg_value = val;
			xa_log("reg: %08x = %08x (%d)\n", addr, val, g_xa.reg_status);
		} else {
			xa_mt_poke(&g_dongle.mt, addr, val);
			g_xa.reg_status = 0;
			xa_log("reg: %08x <- %08x\n", addr, val);
		}
		BARRIER();
		g_xa.reg_op = 0;
	}
	if (g_xa.cmd_step) {
		g_xa.cmd_step = 0;
		xa_usbd_run(step_removal, NULL);
	}
	if (g_xa.cmd_pairing) {
		g_xa.cmd_pairing = 0;
		if (g_xa.state == XA_RUNNING)
			xa_dongle_set_pairing(&g_dongle, true);
	}
	g_xa.heartbeat++;
	flush_log(false);
}

static void wait_ms(unsigned int ms)
{
	for (unsigned int i = 0; i < ms; i += 10) {
		service_commands();
		xa_sleep_ms(10);
	}
}

static int start_in(struct xa_xfer *x, u8 ep, u8 *buf, u32 size)
{
	int err = xa_usb_start_in(&g_usb, x, ep, buf, size);

	if (err)
		g_xa.rx_errors++;
	return err;
}

/* hands the frames the IN completions queued to the core (platform_360.c keeps the
 * transfers themselves flowing) */
static void drain_rx(void)
{
	static u32 logged;
	const u8 *data;
	u8 ep;
	int len, n = 0;

	while (n++ < DRAIN_MAX && (len = xa_usb_rx_next(&data, &ep)) > 0) {
		if (logged < 6) {
			logged++;
			xa_log("usb: in %02x, %d bytes\n", ep, len);
		}
		if (ep == EP_IN_CMD)
			g_xa.rx_cmd++;
		else
			g_xa.rx_wlan++;
		xa_dongle_rx(&g_dongle, data, len);
	}
	g_xa.rx_errors = xa_rx_errors + xa_rx_dropped;
}

/* Diagnostic: one 1.5 s buzz, 3 s after a controller is first seen in a slot, with no game
 * involved. Felt: the radio path and the controller handle our rumble packet. */
#define TEST_WAIT_MS 3000
#define TEST_BUZZ_MS 1500
static void rumble_test(struct gip_client *gc, int slot)
{
	static u64 since[4];
	static u8 phase[4]; /* 0 new, 1 waiting, 2 buzzing, 3 reported, 4 done */
	u64 now = xa_now_ms();

	if (phase[slot] == 0) {
		since[slot] = now;
		phase[slot] = 1;
	} else if (phase[slot] == 1 && now - since[slot] >= TEST_WAIT_MS) {
		since[slot] = now;
		phase[slot] = 2;
		xa_log("rumble test: pad %d buzz on\n", slot);
		gip_set_rumble(gc, 60, 60, 60, 60);
	} else if (phase[slot] == 2 || phase[slot] == 3) {
		if (now - since[slot] >= TEST_BUZZ_MS) {
			phase[slot] = 4;
			xa_log("rumble test: pad %d buzz off\n", slot);
			gip_set_rumble(gc, 0, 0, 0, 0);
			return;
		}
		gip_set_rumble(gc, 60, 60, 60, 60); /* a game's value must not cut the test short */
		if (phase[slot] == 2 && now - since[slot] >= 500) {
			phase[slot] = 3;
			xa_log("rumble test: queued %u (0 = not queued), usb out done %u status %08x, encryption %u\n",
			       (u32)gc->rumble_sent[0], (u32)g_usb.bulk_out.done,
			       (u32)g_usb.bulk_out.status, (u32)gc->xc->encryption_enabled);
		}
	}
}

/* Arm the original adapter's USB remote-wake feature. The 02e6 descriptor advertises
 * bmAttributes bit 5; verify that at runtime rather than assuming every adapter supports it.
 * A failed wake setup must never prevent ordinary controller operation. */
static void arm_adapter_remote_wake(struct xa_usb *usb)
{
	u8 config[9], status[2];
	int err;

	g_remote_wake_armed = 0;
	BARRIER();

	if (g_adapter < 0 || adapters[g_adapter].pid != 0x02E6)
		return;

	err = xa_usb_ctrl(usb, 0x80, 0x06, 0x0200, 0, config, sizeof(config));
	if (err != (int)sizeof(config) || config[1] != 0x02 ||
	    !(config[7] & 0x20)) {
		xa_log("usb: 02e6 remote wake not advertised (descriptor result=%d type=%02x attr=%02x)\n",
		       err, config[1], config[7]);
		return;
	}
	xa_log("usb: 02e6 advertises remote wake (bmAttributes=%02x)\n", config[7]);

	/* Standard USB SET_FEATURE(DEVICE_REMOTE_WAKEUP), on the device recipient. */
	err = xa_usb_ctrl(usb, 0x00, 0x03, 0x0001, 0, NULL, 0);
	if (err) {
		xa_log("usb: 02e6 remote-wake arm request failed: %d\n", err);
		return;
	}

	/* GET_STATUS bit 1 confirms that the device accepted the wake-enable request. */
	err = xa_usb_ctrl(usb, 0x80, 0x00, 0, 0, status, sizeof(status));
	if (err != (int)sizeof(status)) {
		xa_log("usb: 02e6 remote-wake status read failed: %d\n", err);
		return;
	}
	if (status[0] & 0x02) {
		g_remote_wake_armed = 1;
		BARRIER();
		xa_log("usb: 02e6 remote wake armed (device status=%02x%02x)\n",
		       status[1], status[0]);
	} else {
		xa_log("usb: 02e6 did not retain remote-wake enable (device status=%02x%02x)\n",
		       status[1], status[0]);
	}
}

static void run_adapter(const u8 *fw, u32 fw_len)
{
	int err;
	u32 pre_ready_dropped;
	u64 run_started = xa_now_ms(), stage_started;

	xa_log("trace: run_adapter ENTER pid=%04x node=%08x fw=%u generation=%u open=%08x/%08x/%08x/%08x\n",
	       g_adapter >= 0 ? adapters[g_adapter].pid : 0, (u32)g_usb.node, fw_len,
	       g_usb.generation, (u32)g_usb.open_status[0], (u32)g_usb.open_status[1],
	       (u32)g_usb.open_status[2], (u32)g_usb.open_status[3]);
	g_shutdown_thread_quiesced = 0;
	g_shutdown_requested = 0;
	g_shutdown_callback_mask = 0;
	BARRIER();
	g_usb.suspending = 0;
	g_remote_wake_armed = 0;

	/* Suppress RX from a previous session and all firmware/radio bring-up. */
	xa_usb_rx_set_ready(0);
	g_usb.reset_pending = 0;
	BARRIER();
	memset(&g_dongle, 0, sizeof(g_dongle));
	g_dongle.ops = &dongle_ops;
	g_dongle.mt.usb = &g_usb;
	g_dongle.no_led = g_xa.no_led;
	if (g_dongle.no_led)
		xa_log("xa: test mode: the LED command is skipped\n");

	for (int i = 0; i < 4; i++) {
		xa_log("trace: endpoint[%d] open_status=%08x\n", i, (u32)g_usb.open_status[i]);
		if (g_usb.open_status[i] < 0) {
			xa_log("xa: endpoint %d did not open: %08x\n", i, (u32)g_usb.open_status[i]);
			g_xa.state = XA_FAILED;
			return;
		}
	}

	g_xa.state = XA_FIRMWARE;
	stage_started = xa_now_ms();
	xa_log("trace: firmware stage BEGIN t=%u fw=%u\n", (u32)stage_started, fw_len);
	err = xa_mt_load_firmware(&g_dongle.mt, fw, fw_len);
	xa_log("trace: firmware stage END elapsed=%u ms result=%d usb_gone=%u broken=%u\n",
	       (u32)(xa_now_ms() - stage_started), err, g_usb.gone, g_usb.broken);
	if (err == XA_MT_REENUMERATE) {
		/* the chip drops off the bus and comes back as a new device; the 360 doesn't
		 * always notice, and then Usbd keeps talking to the old address */
		xa_log("xa: adapter re-enumerating after firmware upload\n");
		g_xa.state = XA_REENUMERATING;
		for (unsigned int ms = 0; ms < REENUMERATE_WAIT_MS && !g_usb.gone; ms += 10)
			wait_ms(10);
		if (!g_usb.gone) {
			xa_log("xa: no removal seen: asking Usbd to re-enumerate it\n");
			if (xa_usbd_reset(&g_usb, g_usb.node))
				xa_log("xa: cannot re-enumerate (a transfer is stuck): re-plug the adapter\n");
		}
		return;
	}
	if (err) {
		xa_log("xa: firmware load failed: %d\n", err);
		g_xa.last_error = err;
		g_xa.state = XA_FAILED;
		return;
	}
	xa_log("xa: firmware running\n");

	stage_started = xa_now_ms();
	xa_log("trace: start IN transfers BEGIN count=%u\n", XA_XFER_IN_COUNT * 2);
	for (int i = 0; i < XA_XFER_IN_COUNT; i++) {
		int cmd_err = start_in(&g_usb.in_cmd[i], EP_IN_CMD, in_cmd_buf[i], sizeof(in_cmd_buf[i]));
		int wlan_err = start_in(&g_usb.in_wlan[i], EP_IN_WLAN, in_wlan_buf[i], sizeof(in_wlan_buf[i]));
		xa_log("trace: IN[%d] cmd=%d wlan=%d\n", i, cmd_err, wlan_err);
	}
	xa_log("trace: start IN transfers END elapsed=%u ms\n", (u32)(xa_now_ms() - stage_started));

	g_xa.state = XA_RADIO;
	stage_started = xa_now_ms();
	xa_log("trace: radio init BEGIN\n");
	err = xa_dongle_init_radio(&g_dongle);
	xa_log("trace: radio init END elapsed=%u ms result=%d\n", (u32)(xa_now_ms() - stage_started), err);
	if (err) {
		xa_log("xa: radio init failed: %d\n", err);
		g_xa.last_error = err;
		g_xa.state = XA_FAILED;
		return;
	}

	/* The RX ring is intentionally quiet until the radio is ready. */
	pre_ready_dropped = xa_usb_rx_set_ready(1);
	xa_log("trace: RX ring enabled; pre-ready=%u ring_drops=%u rx_errors=%u\n",
	       pre_ready_dropped, xa_rx_dropped, xa_rx_errors);
	stage_started = xa_now_ms();
	xa_log("trace: pairing enable BEGIN\n");
	err = xa_dongle_set_pairing(&g_dongle, true);
	xa_log("trace: pairing enable END elapsed=%u ms result=%d\n",
	       (u32)(xa_now_ms() - stage_started), err);
	if (err) {
		xa_log("xa: pairing enable failed: %d\n", err);
		g_xa.last_error = err;
		g_xa.state = XA_FAILED;
		return;
	}
	/* Enable USB remote wake while the adapter is fully operational. The USB
	 * feature remains set until reset/re-enumeration, so shutdown does not need
	 * descriptor reads or control transfers in its sub-second window. */
	stage_started = xa_now_ms();
	arm_adapter_remote_wake(&g_usb);
	xa_log("trace: startup USB remote-wake setup elapsed=%u ms armed=%u\n",
	       (u32)(xa_now_ms() - stage_started), g_remote_wake_armed);
	if (!g_remote_wake_armed)
		xa_log("wake: USB remote wake unavailable; normal controller operation continues\n");

	g_xa.state = XA_RUNNING;
	xa_log("trace: state -> XA_RUNNING total_since_run_adapter=%u ms\n", (u32)(xa_now_ms() - run_started));
	xa_log("xa: radio up, waiting for controllers\n");
	stage_started = xa_now_ms();
	xa_log("trace: READY notification request BEGIN msg=%d\n", XA_NOTIFY_READY);
	xa_xinput_notify(XA_NOTIFY_READY);
	xa_log("trace: READY notification request RETURN elapsed=%u ms\n", (u32)(xa_now_ms() - stage_started));
	xa_usb_out_async(1); /* steady state: never block the loop on an OUT */
	xa_log("trace: async OUT enabled; adapter startup complete total=%u ms\n", (u32)(xa_now_ms() - run_started));

	while (!g_usb.gone && !g_usb.broken && !g_usb.resetting &&
	       !g_usb.suspending && !g_usb.reset_pending && !g_release) {
		maybe_init_xinput();
		if (g_shutdown_requested) {
			xa_log("wake: driver thread received power-down callback mask=%u\n", g_shutdown_callback_mask);
			prepare_remote_wake();
			g_shutdown_thread_quiesced = 1;
			BARRIER();
			return;
		}
		drain_rx();
		xa_dongle_poll(&g_dongle);
		for (int i = 0; i < XA_DONGLE_MAX_CLIENTS; i++) {
			struct gip_client *gc = g_dongle.clients[i] ? g_dongle.clients[i]->priv : NULL;
			struct xa_pad *p;
			u8 left, right;

			if (!gc)
				continue;
			/* a rumble the console asked for, forwarded to the controller */
			p = gc->user;
			if (p && xa_xinput_take_rumble((int)(p - g_xa.pads), &left, &right))
				gip_set_rumble(gc, left, right, left, right);
			if (p)
				rumble_test(gc, (int)(p - g_xa.pads));
			gip_poll(gc);
		}
		service_commands();
		xa_sleep_ms(2);
	}
	if (g_shutdown_requested) {
		xa_log("wake: run_adapter reached EXIT with shutdown request; preparing here mask=%u\n",
		       g_shutdown_callback_mask);
		prepare_remote_wake();
		g_shutdown_thread_quiesced = 1;
		BARRIER();
		xa_log("wake: exit-path preparation returned quiesced=%u wow_ready=%u\n",
		       g_shutdown_thread_quiesced, g_wow_ready);
		xa_flush_log();
		return;
	}
	xa_log("trace: run_adapter EXIT without shutdown request gone=%u broken=%u resetting=%u suspending=%u reset_pending=%u release=%u node=%08x adapter=%d pid=%04x elapsed=%u ms\n",
	       g_usb.gone, g_usb.broken, g_usb.resetting, g_usb.suspending, g_usb.reset_pending,
	       g_release, (u32)g_usb.node, g_adapter,
	       g_adapter >= 0 ? adapters[g_adapter].pid : 0, (u32)(xa_now_ms() - run_started));
	xa_usb_out_async(0); /* back to synchronous for any teardown / next bring-up */
	if (g_usb.broken)
		xa_log("xa: a USB transfer timed out; waiting for the adapter to be re-plugged\n");
}

/* Boot-time adapter pickup is handled after firmware loading by the validated
 * 9199 root-hub event rescan below. The class-driver link itself stays on Usbd's DPC. */

/* the calling thread's KTHREAD: PCR (r13) + 0x100 */
static u8 *current_kthread(void)
{
	u32 pcr;

	__asm__ volatile("mr %0, 13" : "=r"(pcr));
	return *(u8 **)(pcr + 0x100);
}

/* Suspend handoff on XA's normal USB-owning thread. */
static void prepare_remote_wake(void)
{
	int err;
	u64 prep_started = xa_now_ms(), stage_started;

	g_wow_ready = 0;
	xa_log("trace: wake preparation ENTER node=%08x pid=%04x state=%u\n",
	       (u32)g_usb.node, g_adapter >= 0 ? adapters[g_adapter].pid : 0,
	       g_xa.state);
	if (!g_usb.node || g_usb.gone || g_usb.broken || g_adapter < 0 ||
	    adapters[g_adapter].pid != 0x02E6) {
		xa_log("wake: preparation skipped (adapter unavailable or not original 02e6)\n");
		xa_flush_log();
		return;
	}

	xa_log("wake: preparing original 02e6 adapter for Guide wake\n");
	stage_started = xa_now_ms();
	err = xa_usb_out_flush(&g_usb);
	xa_log("trace: wake initial OUT flush elapsed=%u ms result=%d\n",
	       (u32)(xa_now_ms() - stage_started), err);
	if (err && err != -XA_EIO) {
		xa_log("wake: controller traffic flush failed: %d\n", err);
		xa_flush_log();
		return;
	}

	/* MS-GIPUSB requires OFF followed immediately by STOP. */
	for (int i = 0; i < XA_DONGLE_MAX_CLIENTS; i++) {
		struct gip_client *gc = g_dongle.clients[i] ?
			g_dongle.clients[i]->priv : NULL;
		if (!gc)
			continue;
		stage_started = xa_now_ms();
		err = gip_power_off(gc);
		xa_log("trace: wake GIP OFF/STOP client=%d elapsed=%u ms result=%d\n",
		       i + 1, (u32)(xa_now_ms() - stage_started), err);
		if (err)
			xa_log("wake: GIP OFF/STOP failed for client %d: %d\n", i + 1, err);
	}
	stage_started = xa_now_ms();
	err = xa_usb_out_flush(&g_usb);
	xa_log("trace: wake GIP OUT flush elapsed=%u ms result=%d\n",
	       (u32)(xa_now_ms() - stage_started), err);
	if (err && err != -XA_EIO) {
		xa_log("wake: GIP shutdown flush failed: %d\n", err);
		xa_flush_log();
		return;
	}

	/* OFF/STOP has been sent and flushed. Association bookkeeping is not a
	 * readiness condition for USB remote wake, so don't wait for it here. */
	{
		u32 active = 0;
		for (int i = 0; i < XA_DONGLE_MAX_CLIENTS; i++) {
			struct gip_client *gc = g_dongle.clients[i] ?
				g_dongle.clients[i]->priv : NULL;
			if (gc && gc->identified)
				active++;
		}
		xa_log("wake: proceeding without GIP disconnect wait; active sessions=%u, associations=%u\n",
		       active, g_dongle.client_count);
	}
	stage_started = xa_now_ms();
	err = xa_dongle_set_pairing(&g_dongle, false);
	xa_log("trace: wake pairing-off elapsed=%u ms result=%d\n",
	       (u32)(xa_now_ms() - stage_started), err);
	if (err)
		xa_log("wake: pairing-off command failed: %d\n", err);
	stage_started = xa_now_ms();
	err = xa_usb_out_flush(&g_usb);
	xa_log("trace: wake pairing OUT flush elapsed=%u ms result=%d\n",
	       (u32)(xa_now_ms() - stage_started), err);
	if (err && err != -XA_EIO) {
		xa_log("wake: pairing-off flush failed: %d\n", err);
		xa_flush_log();
		return;
	}

	xa_usb_out_async(0);
	xa_usb_rx_set_ready(0);
	stage_started = xa_now_ms();
	err = xa_usb_stop_in(&g_usb);
	xa_log("trace: wake stop-IN elapsed=%u ms result=%d\n",
	       (u32)(xa_now_ms() - stage_started), err);
	if (err) {
		xa_log("wake: could not quiesce USB receive transfers: %d\n", err);
		xa_flush_log();
		return;
	}

	stage_started = xa_now_ms();
	err = xa_mt_suspend_radio(&g_dongle.mt);
	xa_log("trace: wake MT7612 suspend elapsed=%u ms result=%d\n",
	       (u32)(xa_now_ms() - stage_started), err);
	if (err) {
		xa_log("wake: MT7612 WoW setup failed: %d\n", err);
		xa_flush_log();
		return;
	}

	/* USB remote wake was enabled and verified during adapter startup. Do not
	 * issue control transfers now: retail shutdown may finish in under a second. */
	if (!g_remote_wake_armed) {
		xa_log("wake: USB remote wake was not armed during startup; cannot suspend adapter\n");
		xa_flush_log();
		return;
	}
	stage_started = xa_now_ms();
	err = usbd_suspend_adapter_port();
	xa_log("trace: wake EHCI port suspend elapsed=%u ms result=%d\n",
	       (u32)(xa_now_ms() - stage_started), err);
	if (err) {
		xa_log("wake: host-side USB port suspend failed; allowing ordinary power-down\n");
		xa_flush_log();
		return;
	}

	g_wow_ready = 1;
	BARRIER();
	xa_log("wake: MT7612 WoW active and USB remote wake armed\n");
	xa_log("trace: wake preparation COMPLETE total=%u ms\n",
	       (u32)(xa_now_ms() - prep_started));
	xa_flush_log();
}

/* Log routine-5 hook entry and the reason it is accepted or rejected. */
BODY void XaHalReturnToFirmwareHookC(u32 routine)
{
	xa_log("wake: HalReturnToFirmware ENTER routine=%u state=%u node=%08x gone=%u broken=%u adapter=%d pid=%04x driver_thread=%08x current_thread=%08x requested=%u callback_mask=%u quiesced=%u wow_ready=%u\n",
	       routine, g_xa.state, (u32)g_usb.node, g_usb.gone, g_usb.broken,
	       g_adapter, g_adapter >= 0 ? adapters[g_adapter].pid : 0,
	       (u32)g_driver_kthread, (u32)current_kthread(),
	       g_shutdown_requested, g_shutdown_callback_mask,
	       g_shutdown_thread_quiesced, g_wow_ready);
	if (routine == 5) {
		const char *reason = NULL;

		if (!pHalIsExecutingPowerDownDpc)
			reason = "DPC query unavailable";
		else if (pHalIsExecutingPowerDownDpc())
			reason = "called from power-down DPC";
		else if (current_kthread() == g_driver_kthread)
			reason = "called on driver thread";
		else if (g_xa.state != XA_RUNNING)
			reason = "driver not running";
		else if (!g_usb.node || g_usb.gone || g_usb.broken)
			reason = "USB adapter unavailable";
		else if (g_adapter < 0 || adapters[g_adapter].pid != 0x02E6)
			reason = "adapter is not original 02e6";

		xa_log("wake: HalReturnToFirmware(5) entered (%s)\n",
		       reason ? reason : "accepted");
		if (!reason) {
			if (!g_shutdown_requested) {
				g_shutdown_thread_quiesced = 0;
				g_wow_ready = 0;
				BARRIER();
				xa_log("wake: requesting driver-thread suspend preparation\n");
				g_shutdown_requested = 1;
				BARRIER();
			} else {
				xa_log("wake: power-down callback already requested preparation mask=%u quiesced=%u wow_ready=%u\n",
				       g_shutdown_callback_mask, g_shutdown_thread_quiesced, g_wow_ready);
			}
			{
				u64 wait_started = xa_now_ms();
				for (u32 ms = 0; ms < 4500 && !g_shutdown_thread_quiesced; ms++)
					xa_sleep_ms(1);
				xa_log("trace: HAL shutdown handoff wait elapsed=%u ms quiesced=%u wow_ready=%u\n",
				       (u32)(xa_now_ms() - wait_started),
				       g_shutdown_thread_quiesced, g_wow_ready);
			}

			if (g_shutdown_thread_quiesced && g_wow_ready)
				xa_log("wake: preparation complete; continuing normal power-down\n");
			else
				xa_log("wake: preparation did not complete; continuing normal power-down\n");
			/* The driver thread is quiesced now; flush its final preparation logs. */
			xa_flush_log();
		}
	}

	((void (*)(u32))d_hal_return.trampoline)(routine);
}
static void raise_priority(void)
{
	u8 *kt = current_kthread();

	KeSetBasePriorityThread(kt, (u32)(THREAD_PRIORITY - kt[KTHREAD_PRIORITY_BASE]));
	xa_log("xa: driver thread priority %u (process base %u, allowed %u..%u)\n",
	       kt[KTHREAD_PRIORITY], kt[KTHREAD_PRIORITY_BASE], kt[KTHREAD_PRIORITY_MIN],
	       kt[KTHREAD_PRIORITY_MAX]);
}

/* XAM export 462 reports dashboard state. A watcher waits independently while USB/radio
 * startup proceeds; no XNotify calls are made during this early startup. */
u32 XaDashboardWaitThread(void *context);

static bool wait_for_dashboard(void)
{
	typedef u32 (*is_current_title_dash_t)(void);
	HANDLE xam;
	void *fn = 0;

	for (unsigned int ms = 0; ms < BOOT_RETRY_MS; ms += 250) {
		if (XexGetModuleHandle("xam.xex", &xam) >= 0) {
			fn = 0;
			XexGetProcedureAddress(xam, ORD_XamIsCurrentTitleDash, &fn);
			if (fn && ((is_current_title_dash_t)fn)()) {
				xa_log("xa: dashboard detected; settling for %u ms\n", DASHBOARD_SETTLE_MS);
				flush_log(true);
				wait_ms(DASHBOARD_SETTLE_MS);
				return true;
			}
		}
		wait_ms(250);
	}
	/* Keep the old 30-second safety fallback for unusual/custom dashboard setups. */
	xa_log("xa: dashboard signal not seen within %u ms; using fallback\n", BOOT_RETRY_MS);
	flush_log(true);
	return false;
}

/* This watcher does not touch XInput or the UI. It only publishes the dashboard-safe
 * point so the driver thread can install XAM hooks without pausing USB/GIP servicing. */
BODY u32 XaDashboardWaitThreadC(void *context)
{
	(void)context;
	bool detected = wait_for_dashboard();
	g_dashboard_ready = 1;
	BARRIER();
	xa_log("trace: dashboard watcher complete detected=%u\n", detected);
	xa_flush_log();
	ExTerminateThread(0);
	return 0;
}

static void maybe_init_xinput(void)
{
	int err;
	u64 now = xa_now_ms();

	if (!g_dashboard_ready || g_xinput_ready || g_xinput_failed ||
	    now - g_xinput_last_attempt < 250)
		return;
	g_xinput_last_attempt = now;
	err = xa_xinput_init();
	xa_log("trace: deferred XInput init result=%d dashboard=%u\n", err, g_dashboard_ready);
	if (err == -XA_ENODEV)
		return;
	if (err) {
		g_xinput_failed = 1;
		xa_log("xinput: deferred setup failed permanently: %d\n", err);
		return;
	}
	g_xinput_ready = 1;
	BARRIER();
	for (int i = 0; i < 4; i++) {
		if (g_xa.pads[i].connected) {
			xa_log("xinput: binding controller already present in slot %d\n", i);
			xa_xinput_bind(i);
		}
	}
}

BODY u32 XaThreadC(void *context)
{
	if (context) { /* start() gave up: all that is left to do is to say why */
		for (;;) {
			flush_log(false);
			xa_sleep_ms(500);
		}
	}
	g_driver_kthread = current_kthread();
	xa_log("xa: driver thread started, stage %d\n", (int)XA_STAGE);
	raise_priority();
	flush_log(true);
	if (XA_STAGE < 5)
		for (;;)
			wait_ms(1000);
	/* USB, firmware and radio can initialise during the intro. A separate watcher
	 * waits for the dashboard-safe point; XInput hooks are installed later while the
	 * driver thread continues servicing USB/GIP. */
	if (XA_STAGE >= 6) {
		HANDLE watcher;
		u32 watcher_tid, watcher_status;
		xa_log("xa: starting asynchronous dashboard watcher\n");
		watcher_status = (u32)ExCreateThread(&watcher, THREAD_STACK, &watcher_tid, 0,
						     (void *)XaDashboardWaitThread, 0, THREAD_FLAGS);
		xa_log("trace: dashboard watcher create status=%08x tid=%u\n",
		       watcher_status, watcher_tid);
		if (!(watcher_status >> 31))
			NtClose(watcher);
		else {
			xa_log("xa: dashboard watcher unavailable; using safe blocking fallback\n");
			wait_for_dashboard();
			g_dashboard_ready = 1;
			BARRIER();
		}
	} else {
		g_dashboard_ready = 1;
		BARRIER();
	}
	{
		int have_firmware = 0, attempts = 0;
		u64 stage = xa_now_ms();
		for (unsigned int ms = 0; ms <= BOOT_RETRY_MS; ms += 1000) {
			attempts++;
			have_firmware = load_all_firmware();
			if (have_firmware || ms == BOOT_RETRY_MS)
				break;
			maybe_init_xinput();
			wait_ms(1000);
		}
		xa_log("trace: firmware search attempts=%d elapsed=%u ms found=%d\n",
		       attempts, (u32)(xa_now_ms() - stage), have_firmware);
		if (!have_firmware) {
			xa_log("xa: no firmware found after %u s, giving up\n", BOOT_RETRY_MS / 1000);
			g_xa.state = XA_NO_FIRMWARE;
			xa_xinput_notify(XA_NOTIFY_NO_FIRMWARE);
			for (;;)
				wait_ms(1000);
		}
	}

	/* Do not synthesize a port event until the class-driver link DPC has
	 * published the entry into the retail Usbd list. */
	{
		u64 stage = xa_now_ms();
		for (unsigned int ms = 0; ms < 10000 && !g_driver_linked; ms += 10)
			wait_ms(10);
		xa_log("trace: class-driver link wait elapsed=%u ms linked=%u\n",
		       (u32)(xa_now_ms() - stage), g_driver_linked);
	}
	if (!g_driver_linked) {
		xa_log("usb: class-driver link DPC did not complete; refusing boot rescan\n");
		g_xa.state = XA_FAILED;
		for (;;)
			wait_ms(1000);
	}
	/* Run the native 9199 root-hub event path on Usbd's DPC. */
	xa_log("xa: rescanning connected USB ports left unclaimed at boot\n");
	for (u32 c = 0; c < 4; c++)
		g_boot_rescan_attempted[c] = 0;
	BARRIER();
	{
		u64 stage = xa_now_ms();
		unsigned int attempts = 0;
		for (unsigned int attempt = 0; attempt < 120; attempt++) {
			attempts++;
			g_boot_rescan_done = 0;
			g_boot_rescan_busy = 0;
			BARRIER();
			xa_usbd_run(rescan_boot_ports, NULL);
			for (unsigned int ms = 0; ms < 500 && !g_boot_rescan_done; ms += 10)
				wait_ms(10);
			BARRIER();
			if (!g_boot_rescan_done) {
				xa_log("usb: boot rescan DPC did not complete\n");
				break;
			}
			if (!g_boot_rescan_busy)
				break;
			if (attempt != 119)
				wait_ms(250);
		}
		xa_log("trace: boot USB rescan attempts=%u elapsed=%u ms done=%u busy=%u\n",
		       attempts, (u32)(xa_now_ms() - stage), g_boot_rescan_done, g_boot_rescan_busy);
	}
	xa_log("xa: waiting for an adapter\n");

	for (;;) {
		void *node;
		u32 generation;
		int a;

		while (!g_usb.node || g_usb.gone) {
			maybe_init_xinput();
			if (g_release)
				do_release();
			wait_ms(10);
		}
		xa_log("trace: adapter wait released node=%08x pid=%04x generation=%u state=%u\n",
		       (u32)g_usb.node, g_adapter >= 0 ? adapters[g_adapter].pid : 0,
		       g_usb.generation, g_xa.state);
		node = g_usb.node;
		generation = g_usb.generation;
		a = g_adapter;
		xa_log("xa: adapter %08x (%04x)\n", (u32)node, adapters[a].pid);
		if (!g_fw[a].data)
			load_all_firmware(); /* it may have been copied since boot */
		g_xa.firmware_size = g_fw[a].len;
		if (g_fw[a].data) {
			run_adapter(g_fw[a].data, g_fw[a].len);
		} else {
			xa_log("xa: no %s for this adapter\n", adapters[a].firmware);
			g_xa.state = XA_NO_FIRMWARE;
			xa_xinput_notify(adapters[a].no_firmware);
		}

		if (g_shutdown_requested) {
			g_shutdown_thread_quiesced = 1;
			BARRIER();
			for (;;)
				xa_sleep_ms(1000);
		}

		/* gone, or unusable until it is re-plugged: drop clients, wait for removal
		 * (not after the firmware upload: the chip is resetting itself). Compare
		 * nodes: after a re-enumeration the new device may already be added. */
		if (g_xa.state != XA_REENUMERATING && g_xa.state != XA_NO_FIRMWARE &&
		    !g_usb.reset_pending)
			xa_dongle_stop(&g_dongle);
		if (g_release)
			do_release();
		while (g_usb.generation == generation && g_usb.node == node && !g_usb.gone) {
			maybe_init_xinput();
			wait_ms(10);
		}
		if (g_xa.state != XA_REENUMERATING)
			xa_log("xa: adapter removed\n");
	}
}

/* ---- start ---------------------------------------------------------------------------------- */

static int resolve(HANDLE krnl, u32 ordinal, void *out)
{
	void *p = 0;

	XexGetProcedureAddress(krnl, ordinal, &p);
	if (!p) {
		g_xa.state = XA_RESOLVE_FAILED;
		g_xa.last_error = ordinal;
		return 0;
	}
	*(void **)out = p;
	return 1;
}

static int check_code(u32 addr, u32 expected)
{
	if (*(volatile u32 *)addr == expected)
		return 1;
	g_xa.state = XA_CODE_MISMATCH;
	g_xa.last_error = addr;
	return 0;
}

/* a start() check failed: record it, and run a thread that only writes the log file */
static void report_start_failure(void)
{
	HANDLE thread;
	u32 tid;

	xa_log("xa: start failed: state %u, at/ordinal %08x\n", g_xa.state, (u32)g_xa.last_error);
	ExCreateThread(&thread, THREAD_STACK, &tid, 0, (void *)XaThread, (void *)1, THREAD_FLAGS);
}

static void start(void)
{
	HANDLE krnl, thread;
	u32 tid;

	g_xa.state = XA_STARTED;
	g_xa.log_addr = (u32)&xa_log_ring;
	if (XA_STAGE < 2)
		return;
	if (XexGetModuleHandle("xboxkrnl.exe", &krnl) < 0)
		return;
	XexGetModuleHandle(XA_NAME, &g_self); /* for self-unload */
	XexGetProcedureAddress(krnl, ORD_XexUnloadImageAndExitThread, (void **)&pXexUnloadAndExit);
	if (!resolve(krnl, ORD_KeInitializeDpc, &ke_dpc.initialize) ||
	    !resolve(krnl, ORD_KeInsertQueueDpc, &ke_dpc.insert) ||
	    !resolve(krnl, ORD_UsbdResetDevice, &usbd.reset_device) ||
	    !resolve(krnl, ORD_UsbdCancelAsyncTransfer, &usbd.cancel_async_transfer) ||
	    !resolve(krnl, ORD_UsbdAddDeviceComplete, &usbd.add_device_complete) ||
	    !resolve(krnl, ORD_UsbdOpenDefaultEndpoint, &usbd.open_default_endpoint) ||
	    !resolve(krnl, ORD_UsbdOpenEndpoint, &usbd.open_endpoint) ||
	    !resolve(krnl, ORD_UsbdQueueAsyncTransfer, &usbd.queue_async_transfer) ||
	    !resolve(krnl, ORD_UsbdQueueCloseDefaultEndpoint, &usbd.queue_close_default_endpoint) ||
	    !resolve(krnl, ORD_UsbdQueueCloseEndpoint, &usbd.queue_close_endpoint) ||
	    !resolve(krnl, ORD_UsbdRemoveDeviceComplete, &usbd.remove_device_complete))
		goto failed;

	/* Register the Xbox 360 HAL and XAM power-down callbacks. Their callbacks
	 * only set a flag; the driver thread performs the USB/radio operations. */
	{
		void *register_fn = NULL;
		XexGetProcedureAddress(krnl, ORD_HalRegisterPowerDownCallback, &register_fn);
		if (register_fn) {
			xa_log("wake: registering HAL callback export=%08x callback=%08x\n",
			       (u32)register_fn, (u32)XaHalPowerDownCallback);
			((void (*)(void *))register_fn)((void *)XaHalPowerDownCallback);
			xa_log("wake: HAL callback registration call returned; API provides no status\n");
		} else {
			xa_log("wake: HalRegisterPowerDownCallback ordinal 637 unavailable\n");
		}
		register_fn = NULL;
		XexGetProcedureAddress(krnl, ORD_HalRegisterXamPowerDownCallback, &register_fn);
		if (register_fn) {
			xa_log("wake: registering XAM callback export=%08x callback=%08x\n",
			       (u32)register_fn, (u32)XaHalXamPowerDownCallback);
			((void (*)(void *))register_fn)((void *)XaHalXamPowerDownCallback);
			xa_log("wake: XAM callback registration call returned; API provides no status\n");
		} else {
			xa_log("wake: HalRegisterXamPowerDownCallback ordinal 701 unavailable\n");
		}
	}

	/* Resolve 9199's HalReturnToFirmware and DPC-context query before hooking power-off. */
	{
		void *hal_return = NULL, *is_power_down_dpc = NULL;
		XexGetProcedureAddress(krnl, ORD_HalReturnToFirmware, &hal_return);
		XexGetProcedureAddress(krnl, ORD_HalIsExecutingPowerDownDpc, &is_power_down_dpc);
		if (hal_return && is_power_down_dpc) {
			pHalIsExecutingPowerDownDpc = (u32 (*)(void))is_power_down_dpc;
			if (detour_install(&d_hal_return, "HalReturnToFirmware", hal_return,
					   (void *)XaHalReturnToFirmwareHook)) {
				pHalIsExecutingPowerDownDpc = NULL;
				xa_log("wake: could not hook HalReturnToFirmware\n");
			} else {
				xa_log("wake: normal power-down hook installed\n");
			}
		} else {
			xa_log("wake: 9199 HAL power-down exports unavailable; wake hook disabled\n");
		}
	}

	/* The class-driver list walk, the wireless driver entry and Usbd's DPC as 9199 has them:
	 * 0x800CD36C lis r11,0x8015 / 0x800CD374 addi r30,r11,-0x2518 (the list head) in the walk,
	 * and the add-device pointer of the FF/5D/81 entry. The list must already be initialised,
	 * and Usbd's DPC set up (type 0x0013, the known routine). */
	/* KeInitializeDpc creates target=0 DPCs; KeInsertQueueDpc resolves
	 * target=0 to the current processor. The root-port interrupt callback
	 * queues its hub DPC with target=0, so it stays on the interrupt's CPU. */
	if (!check_code(0x800CF6E8, 0x817CDB38) ||
	    !check_code(0x800CF6F0, 0x7D7E5A14) ||
	    !check_code(0x800CF6F4, 0x386B28C0) ||
	    !check_code(0x800CF6F8, 0x4BFFF1D9) ||
	    !check_code(0x800CF6FC, 0x3BDE0284) ||
	    !check_code(0x800CF700, 0x3BBD0001) ||
	    !check_code(0x800CF704, 0x2B1E0A10) ||
	    !check_code(0x800CE8E0, 0x396BDCC0) ||
	    !check_code(0x800CE8E4, 0x5487103A) ||
	    !check_code(0x800CE8F0, 0x7C67592E) ||
	    !check_code(0x800D64CC, 0x9B9F006A) ||
	    !check_code(0x800D64D0, 0x90BF0044) ||
	    !check_code(0x800D64D4, 0x90DF0040) ||
	    !check_code(0x800D64D8, 0x93BF0070) ||
	    !check_code(0x800D64DC, 0x93DF0074) ||
	    !check_code(0x800D64E8, 0x993F0068) ||
	    !check_code(0x800D64F0, 0x4BFF8409) ||
	    !check_code(0x800D64FC, 0x388B62D8) ||
	    !check_code(0x800D6500, 0x387F0014) ||
	    !check_code(0x800D6504, 0x4BF9A43D) ||
	    !check_code(0x800D62D8, 0x7D8802A6) ||
	    !check_code(0x800D6478, 0x4BFFDB21) ||
	    !check_code(0x800D3944, 0x989F006A) ||
	    !check_code(0x800D3948, 0x90BF0044) ||
	    !check_code(0x800D394C, 0x90DF0040) ||
	    !check_code(0x800D3950, 0x93DF0070) ||
	    !check_code(0x800D3954, 0x915F0074) ||
	    !check_code(0x800D3960, 0x993F0068) ||
	    !check_code(0x800D3964, 0x4BFFAF95) ||
	    !check_code(0x800D3970, 0x388B3538) ||
	    !check_code(0x800D3974, 0x387F0014) ||
	    !check_code(0x800D3978, 0x4BF9CFC9) ||
	    !check_code(0x800D3990, 0x388B35E0) ||
	    !check_code(0x800D3998, 0x4BF9ACE1) ||
	    !check_code(0x800D3468, 0x7D8802A6) ||
	    !check_code(0x800D3474, 0x7C7D1B78) ||
	    !check_code(0x800D3480, 0x897D0068) ||
	    !check_code(0x800D3484, 0x815D0070) ||
	    !check_code(0x800D348C, 0x397F0015) ||
	    !check_code(0x800D3498, 0x7FC0DC2C) ||
	    !check_code(0x800D3528, 0x4BFFB6E9) ||
	    !check_code(0x800D3538, 0x7D8802A6) ||
	    !check_code(0x800D354C, 0x3BE3FFEC) ||
	    !check_code(0x800D35C4, 0x4BFFFEA5) ||
	    !check_code(0x80070940, 0x39600000) ||
	    !check_code(0x80070944, 0x9083000C) ||
	    !check_code(0x8007094C, 0x90A30010) ||
	    !check_code(0x80070954, 0xB1430000) ||
	    !check_code(0x80070958, 0x99630003) ||
	    !check_code(0x80070980, 0x8BBF0003) ||
	    !check_code(0x80070988, 0x281D0000) ||
	    !check_code(0x800709A8, 0x7DAB6B78) ||
	    !check_code(0x800709AC, 0x3BCB0100) ||
	    !check_code(0x800709B0, 0x896D010C) ||
	    !check_code(0x800709B4, 0x3BAB0001) ||
	    !check_code(0x800CC344, 0x388BC2E0) ||
	    !check_code(0x800CC358, 0x4BFA45E9) ||
	    !check_code(0x800CC35C, 0x39400003) ||
	    !check_code(0x800CC374, 0x995F013F) ||
	    !check_code(0x800CC378, 0x388BBEC8) ||
	    !check_code(0x800CC37C, 0x387F0128) ||
	    !check_code(0x800CC380, 0x4BFA22F9) ||
	    !check_code(0x800D4008, 0x7C8B2378) ||
	    !check_code(0x800D4014, 0x7D203C2C) ||
	    !check_code(0x800D4018, 0x7D00542C) ||
	    !check_code(0x800D406C, 0x38630014) ||
	    !check_code(0x800D4070, 0x4BF9C8F0) ||
	    !check_code(0x800CD360, 0x7D8802A6) ||
	    !check_code(0x800CD36C, 0x3D608015) ||
	    !check_code(0x800CD374, 0x3BCBDAE8) ||
	    !check_code(0x800CD384, 0x817F0014) ||
	    !check_code(0x800CD390, 0x7D6903A6) ||
	    !check_code(0x800CD394, 0x4E800421) ||
	    !check_code(0x800CD3A0, 0x83FF0000) ||
	    !check_code(0x800CD3A4, 0x7F1FF040) ||
	    !check_code(K_WGC_DRIVER + 0x0C, K_WGC_ADD_DEVICE) ||
	    !check_code(K_USBD_MARK_PORT, 0x7D8802A6) ||
	    !check_code(K_USBD_ADD_PORT, 0x7D8802A6) ||
	    !check_code(K_USBD_ADD_PORT + 0x18, 0x396BDCD0) ||
	    !check_code(K_USBD_ADD_PORT + 0x1C, 0x554A173A) ||
	    !check_code(0x800CE3F0 + 0x10, 0x3BE3FFCC) ||
	    !check_code(0x800CE4C4, 0x81430030) ||
	    !check_code(0x800CE4CC, 0x916A0004) ||
	    !check_code(0x800CF3E4, 0x5569173A) ||
	    !check_code(0x800D1FD0, 0x392BBDB0) ||
	    !check_code(0x800D1FEC, 0x396BFF88) ||
	    !check_code(0x800CEABC, 0x996A0008) ||
	    !check_code(0x800CF678, 0x7D8802A6) ||
	    !check_code(0x800D6490, 0x7D8802A6) ||
	    !check_code(0x800D3918, 0x7D8802A6) ||
	    !check_code(0x800CEC10, 0x7D8802A6) ||
	    !check_code(0x800CEC58, 0x807F0048) ||
	    !check_code(0x800CEC6C, 0x807F0048) ||
	    !check_code(0x800CE8F8, 0x8943006A) ||
	    !check_code(0x800D3FBC, 0x550907BD) ||
	    !check_code(0x800D3FC8, 0x550707FF) ||
	    !check_code(0x800CEC2C, 0x8BDF0069) ||
	    !check_code(0x800CEC5C, 0x4BFFFDC5) ||
	    !check_code(0x800CEC64, 0x7D7EF378) ||
	    !check_code(0x800CEC70, 0x4BFFF8D9) ||
	    !check_code(0x800CEC88, 0x7FDE5878) ||
	    !check_code(0x800CEC8C, 0x4BFFFD95) ||
	    !check_code(0x800D171C, 0x812ADAD4) ||
	    !check_code(0x800D1720, 0x912B0004) ||
	    !check_code(0x800D1724, 0x916ADAD4) ||
	    !check_code(0x800CED00, 0x7D8802A6) ||
	    !check_code(0x800CED24, 0x8967000B) ||
	    !check_code(0x800CED30, 0x2B0B0005) ||
	    !check_code(0x800CED3C, 0x409A0088) ||
	    !check_code(0x800CED6C, 0x2F040000) ||
	    !check_code(0x800CEDC4, 0x2F040000) ||
	    !check_code(0x800CEDCC, 0x93C70004) ||
	    !check_code(0x800CEDEC, 0x40820018) ||
	    !check_code(0x800CEE04, 0x8927000A) ||
	    !check_code(0x800CEE10, 0x396BDB40) ||
	    !check_code(0x800CEE24, 0x7FC9592E) ||
	    !check_code(0x800CEE48, 0x8943000A) ||
	    !check_code(0x800CEE5C, 0x7D6A582E) ||
	    !check_code(0x800CF70C, 0x3BDF32D0) ||
	    !check_code(0x800CF710, 0x3BBF4BD0) ||
	    !check_code(0x800CF720, 0x3B9F38D0) ||
	    !check_code(0x800CF724, 0x3B7F4BD4) ||
	    !check_code(0x800CF75C, 0x395F2200) ||
	    !check_code(0x800CF7A0, 0x395F2240) ||
	    !check_code(0x800CF7D8, 0x395F2000) ||
	    !check_code(0x800CF810, 0x395F2100) ||
	    !check_code(0x800CF774, 0x60E73000) ||
	    !check_code(0x800CF7B0, 0x60E75000) ||
	    !check_code(0x800CF7E8, 0x60E72000) ||
	    !check_code(0x800CF820, 0x60E74000) ||
	    !check_code(0x800CF764, 0x39200004) ||
	    !check_code(0x800CF7A4, 0x39200005) ||
	    !check_code(0x800CF7DC, 0x39200004) ||
	    !check_code(0x800CF814, 0x39200005) ||
	    !check_code(0x800CF78C, 0x387F24E8) ||
	    !check_code(0x800CF7C4, 0x387F2594) ||
	    !check_code(0x800CF7FC, 0x387F2360) ||
	    !check_code(0x800CF834, 0x387F2424) ||
	    !check_code(0x800CE5B4, 0x508716FA) ||
	    !check_code(0x800CE5C0, 0x98EB0008) ||
	    !check_code(0x800CE5E4, 0x992B000D) ||
	    !check_code(0x800CE5E8, 0x9903000E) ||
	    !check_code(0x800CD794, 0x2B0B0000) ||
	    !check_code(0x800CD79C, 0x419A0018) ||
	    !check_code(0x800CD7B4, 0x3C80C000) ||
	    !check_code(0x800CD7B8, 0x60840001) ||
	    !check_code(0x800CD7BC, 0x48001545) ||
	    !check_code(0x800CD7A4, 0x816B000C) ||
	    !check_code(0x800CD7A8, 0x7D6903A6) ||
	    !check_code(0x800CD7AC, 0x4E800421) ||
	    !check_code(0x800CE898, 0x39200000) ||
	    !check_code(0x800CE89C, 0x3940005F) ||
	    !check_code(0x800CE8A0, 0x396405F0) ||
	    !check_code(0x800CE8B8, 0x912B0000) ||
	    !check_code(0x800CE8BC, 0x396BFFF0) ||
	    !check_code(0x800CE844, 0x8944000A) ||
	    !check_code(0x800CE84C, 0x396BDB40) ||
	    !check_code(0x800CE850, 0x554A103E) ||
	    !check_code(0x800CE854, 0x7D6A582E) ||
	    !check_code(0x800CDF30, 0x396BDB40) ||
	    !check_code(0x800CDF40, 0x889E000A) ||
	    !check_code(0x800CDF4C, 0x5484103E) ||
	    !check_code(0x800CDF60, 0x7CE4592E) ||
	    !check_code(0x800D3F98, 0x89630068) ||
	    !check_code(0x800D3FA0, 0x81430070) ||
	    !check_code(0x800D3FAC, 0x392B0011) ||
	    !check_code(0x800D3FB0, 0x5529103A) ||
	    !check_code(0x800D3FB8, 0x7D00542C) ||
	    !check_code(0x800D3FDC, 0x7D00552C) ||
	    !check_code(0x800D3FE0, 0x7C0006AC) ||
	    !check_code(0x800D3FFC, 0x4BFFAC14))
		goto failed;
	if (!((struct usbd_class_driver *)K_DRIVER_LIST)->flink ||
	    !((struct usbd_class_driver *)K_DRIVER_LIST)->blink) {
		g_xa.state = XA_CODE_MISMATCH;
		g_xa.last_error = K_DRIVER_LIST;
		goto failed;
	}
	if (*(volatile u16 *)K_USBD_TIMER_DPC != 0x0013 ||
	    *(volatile u32 *)(K_USBD_TIMER_DPC + 0x0C) != K_USBD_DPC_ROUTINE) {
		g_xa.state = XA_CODE_MISMATCH;
		g_xa.last_error = K_USBD_TIMER_DPC;
		goto failed;
	}

	/* Target byte is processor+1; retail 9199 routes the controller's
	 * Usbd DPC to hardware thread 2 (value 3). Pin our call DPC there so
	 * its USB callbacks serialize with the controller's work. */
	ke_dpc.usbd_processor = *(volatile u8 *)(K_USBD_TIMER_DPC + 3);
	if (ke_dpc.usbd_processor != 3) {
		g_xa.state = XA_CODE_MISMATCH;
		g_xa.last_error = K_USBD_TIMER_DPC + 3;
		goto failed;
	}
	if (XA_STAGE < 3)
		return;
	xa_usbd_calls_init();

	xa_log("xa: starting\n");
	ExCreateThread(&thread, THREAD_STACK, &tid, 0, (void *)XaThread, 0, THREAD_FLAGS);

	/* flags as the console's own wireless driver has them (interface-level driver) */
	g_driver.flags = *(volatile u32 *)(K_WGC_DRIVER + 0x08);
	g_driver.add_device = XaAddDevice;
	g_driver.remove_device = XaRemoveDevice;
	g_driver.match = XaMatch;

	if (XA_STAGE < 4)
		return;
	/* link on Usbd's processor, serialised with Usbd itself */
	ke_dpc.initialize(&g_link_dpc, (void *)XaLinkDpc, 0);
	g_link_dpc.target_processor = ke_dpc.usbd_processor;
	ke_dpc.insert(&g_link_dpc, 0, 0);
	return;
failed:
	report_start_failure();
}

BODY int DllMainC(unsigned int handle, unsigned int reason, unsigned int reserved)
{
	(void)handle, (void)reserved;
	if (reason == 1 /* DLL_PROCESS_ATTACH */)
		start();
	return 1;
}
