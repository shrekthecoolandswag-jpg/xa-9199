# Internals

How the driver works, and the Xbox 360 retail kernel 9199 behaviour it depends on. Kernel
addresses and ordinals below are for retail 9199 and its matching XAM.

## Layout

| Path | What |
|---|---|
| `core/` | Portable driver: MT76 chip (`mt76.c`), adapter and 802.11 (`dongle.c`), GIP protocol, security handshake and gamepad (`gip.c`), SHA-256/HMAC (`sha256.c`). Talks to the host only through `platform.h`. |
| `xbox360/` | The 360 plugin: Usbd backend (`platform_360.c`), class driver and driver thread (`xa_plugin.c`), XInput presentation (`xinput_360.c`), function hooks (`detour.c`), 64-bit register thunks (`thunks.s`). |
| `linux/` | The same core on libusb (`xadapter`), for testing on a PC or Raspberry Pi. |
| `third_party/micro-ecc/` | ECDH P-256 for the handshake. |

The core is a port of xone (`transport/mt76.c`, `transport/dongle.c`, `bus/`, `auth/`,
`driver/gamepad.c`). Linux infrastructure (URBs, skbs, workqueues, the kernel crypto API) is
replaced by a small platform layer: control and bulk transfers with completion callbacks, a
receive queue, a clock, allocation, logging.

## Adapter

One interface, class/subclass/protocol FF/FF/FF, USB 2.0 high speed: bulk IN 0x84 (commands)
and 0x85 (radio frames), bulk OUT 0x04–0x09, 512-byte packets.

Start-up: the firmware (≈70 KB) is uploaded with vendor control requests and bulk OUT; on a
warm adapter the running firmware is reset instead. Then the radio is initialised (calibration,
channels, MAC address, beacon). Normal startup leaves pairing disabled so previously
paired controllers can reconnect on a stable channel; the adapter's pair button
(`XA_MT_EVT_BUTTON`) opens the 60-second pairing window.

Controllers: 802.11 association, then GIP. The v2 security handshake uses ECDH P-256, a
transcript hash and an HMAC-SHA256 PRF to derive each controller's key; the key goes to the
adapter, which encrypts the radio link in hardware. Input reports, rumble and keep-alives are
GIP messages inside 802.11 QoS-data frames.

## USB on the 360

- **Claiming the adapter.** A class-driver entry linked into the kernel's runtime driver list
  (`0x8014DAE8`, walked by the 9199 class-driver list path at `0x800CD360`) matches 045e:02fe and 045e:02e6. No hooks are involved.
  The link is done in a DPC on Usbd's processor.
- **Transfer API** (hiddriver360 documents the same calls): 740 `UsbdAddDeviceComplete`,
  741 `UsbdCancelAsyncTransfer`, 746 `UsbdOpenDefaultEndpoint`, 747 `UsbdOpenEndpoint`,
  748 `UsbdQueueAsyncTransfer`, 749/750 close default/other endpoint,
  751 `UsbdRemoveDeviceComplete`, 758 `UsbdResetDevice`, 759 `UsbdGetDeviceDescriptor`.
  Queue, close and cancel return nothing; the outcome arrives through the transfer block's
  callback `(transfer, status)` on Usbd's DPC (a cancel completes with `0xC0000120`).
- **Usbd takes no locks.** `UsbdQueueAsyncTransfer` edits an unlocked qTD free list, and the
  kernel's own drivers only call Usbd from its DPC and timers. The driver thread therefore never
  calls Usbd: it posts requests to a ring that a DPC on Usbd's processor executes, and every
  transfer completion drains the ring too, so requests keep flowing when that processor is busy.
- **Outgoing traffic** is a FIFO with one transfer in flight, chained from each completion.
  The thread only appends and never waits, and protocol packets are never dropped.
- **Incoming traffic:** each IN completion copies its frame into a 128 KB ring and re-queues
  the transfer immediately, as xone resubmits its URBs; the driver thread drains the ring.
- **An IN buffer must fit one EHCI transfer descriptor** (≤ 0x5000 bytes from its page start).
  Usbd splits larger buffers without an alternate-next pointer, and after a short packet its
  bookkeeping and the controller disagree. IN buffers are page-aligned and sized accordingly.
- **A control transfer without data gets a NULL buffer.** Usbd adds a data stage whenever the
  pointer is set, even for zero bytes, and the device never completes such a request.
- Plain image memory works as a transfer buffer; Usbd translates each page itself.

## Picking up an adapter that's already plugged in (kernel 9199)

The class-driver entry is linked after the console has already performed its boot USB
enumeration. If the adapter was present before the plugin loaded, the kernel may have
finished its no-match path before XA's class driver entered the runtime list. Linking the
driver alone does not replay that port.

Retail 9199 does **not** export the later `UsbdTitleDriverResetAllUnrecognizedPorts`
helper (its export table ends at ordinal 797; ordinal 890 is not available). Do not use
the later-kernel unrecognized-port table or ordinal 890 on this kernel.

The 9199 root-hub table is at `0x8014DCD0`; its four contexts are published at offsets
`0x24E8`, `0x2594`, `0x2360`, and `0x2424` from the USB allocation pointer at
`0x8014DB38`. Hubs 0 and 2 share the 96-entry, 16-byte port-record pool at allocation
offset `0x32D0` and free-list head at `0x4BD0`. Hubs 1 and 3 share the pool at
`0x38D0` and head at `0x4BD4`. The 16-entry, 120-byte device-object pool is at
`0x8017BDB0`, with free-list head at `0x8014DAD4`. The USB address table at
`0x8014DB40` maps assigned addresses to device-object pointers. Each direct root-port record stores its USB address in byte `+10`.
Retail 9199's `UsbdGetDeviceNode` path reads that byte and indexes the address
table at `0x8014DB40`; a nonzero entry points to an allocated device object in
the separate 16-entry, 120-byte pool. The plugin validates those table pointers
against that pool's free list, then uses the root records' addresses to avoid
re-enumerating already-claimed ports. It checks all four root-hub current/pending
queues before retrying, so a connected port still at USB address zero is retried
only when no controller is enumerating.

The root-hub context fields used here are `+48` current record, `+64` port-record
pool, `+68` pointer to its free-list head, `+72` root node, `+76` pending-record
list, `+104` port count, `+105` connected-state mask, `+106` hub index,
`+112` port-status register base, and `+116` controller context. The kernel reads
little-endian EHCI port status at `hub+112+(17+port)*4`; bit 0 is current connection
and bit 1 is connection-change.

XA validates the 9199 root-hub context, port-record free list, root-node record chain,
device-object free list, and address table. A nonzero address-table entry marks a root
port as already claimed. XA defers while any of the four root contexts has active
current/pending enumeration work. For stable connected, unclaimed ports, XA invokes
the native 9199 root-hub event handler
at `0x800CEC10` with that port's bit set in both the change and connected masks. The
kernel then updates its own state mask and runs its normal MarkPort/AddPort sequence.
This avoids manually replaying internal list operations and leaves recognised devices,
including the mass-storage drive containing `launch.ini`, untouched.

## Presenting controllers to the system

This follows hiddriver360's route:

- Each controller is bound as a virtual device with `XamUserBindDeviceCallback`.
  It is not exported: the plugin reads it from the 9199 kernel callback table at
  `0x8013DB1C` and checks its prologue before use. The adjacent Guide callback is read
  from `0x8013DB18`; the table begins at `0x8013DB0C`.
- Three functions are hooked: `XInputdReadState` (kernel 486) serves the controller state,
  `XamInputGetCapabilities` (xam 401; 9199 has no `GetCapabilitiesEx` export 685)
  reports a standard gamepad, and `XamInputSetState` (xam 402) forwards rumble.
- The Guide button goes through the registered Guide callback, as the console's own
  wireless driver reports it. Kernel exports 524 and 525 publish the Guide and bind
  callbacks in that table; the Guide callback fires on release after a short press.
- Every XAM call (bind, unbind, Guide, notifications) runs on a dedicated thread, never on the
  driver thread.

The hooks (`detour.c`) replace a function's first four instructions with a far branch and run
the originals from a trampoline. Each trampoline builds its branch in a scratch register that
the relocated instructions don't use, decoded per opcode: the XAM functions start with
`mflr r12; bl __savegprlr`, and `__savegprlr` stores r12 as the return address. While a hook is
written, callers are parked on a `b .` instruction.

Notifications use `XNotifyQueueUI` (xam 656). Its third parameter is a 64-bit value; it's
declared 32-bit so that the text and context land in r6 and r7, as XAM expects.

## Threads and priorities

The driver thread is a system thread pinned to hardware thread 2 (the affinity mask is the top
byte of `ExCreateThread`'s flags; without one, a system thread created from a DLL's entry point
is never scheduled). Hardware thread 2 also runs Usbd's DPCs and a XAM worker thread at
priority 6, which is busy while the guide is open. At the default priority of 5 the driver
thread would starve whenever the guide is open, so the thread raises itself to 9 with
`KeSetBasePriorityThread` (ordinal 153); 9 is the maximum for the system process. Its work is
short bursts between 2 ms sleeps, and at most 64 received frames are handled per pass.

## Toolchain constraints

OpenXeChain's clang targets the 32-bit PowerPC SVR4 ABI, while the kernel is built for the
360's 64-bit-register ABI. Four rules follow:

- **Every function the kernel calls** (DllMain, DPCs, thread starts, transfer completions,
  driver callbacks, hooks) goes through a thunk (`thunks.s`) that saves r14–r31 as 64-bit values.
- **No kernel function that takes or returns a 64-bit value by value** is called directly: such
  a value would be passed in a register pair instead of one register.
- **No kernel function with more than eight arguments** is called directly: clang puts the
  ninth on the stack at `96(r1)`, the kernel reads it at `0x54(r1)`. `xa_kcall9` (`thunks.s`)
  takes the arguments as an array and places the ninth there. `NtCreateFile` called directly got stale stack data as its create options,
  and with `FILE_DELETE_ON_CLOSE` among them the firmware file was deleted once read.
- **No floating point.** DPCs have no FP context, and the ABI's variadic prologue saves f1–f8
  unconditionally, so a hard-float `printf`-style function faults in a DPC. The plugin builds
  with `-msoft-float`.

SynthXEX maps only the bytes the PE file contains, so zero-initialised data would fall outside
the loaded image; the plugin builds with `-fno-zero-initialized-in-bss`. `check_xex.py` enforces
both of the last two points.
