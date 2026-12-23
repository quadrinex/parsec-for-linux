/* plh-vigem.sys — minimal WDM driver run by Wine's winedevice in the dedicated prefix only.
 * It exposes the public ViGEmBus device interface so that Parsec's built-in ViGEm gamepad
 * support finds a "bus", and turns the Xbox 360 target reports it submits into plh_pad_evt
 * events that plh-pad-relay.exe collects and forwards to plh-bridge.
 *
 * The bus protocol is the public one of the open-source ViGEmBus/ViGEmClient projects, written
 * here from its documented behaviour: IOCTLs are device type 0x2A, function 0x801.. (plugin,
 * unplug, check version, wait ready) and 0xA00.. (XUSB). Anything unknown is logged to
 * C:\plh-vigem.log and, if it looks like an XUSB report (20 bytes, Size field == 20), is
 * treated as one. Only Xbox 360 wired targets are supported. */
#include <ntddk.h>
#include <ntstrsafe.h>
#include "plh_pad_drv.h"

#define VIGEM_DEVTYPE            0x2A
#define VIGEM_FN_PLUGIN          0x801
#define VIGEM_FN_UNPLUG          0x802
#define VIGEM_FN_VERSION         0x803
#define VIGEM_FN_READY           0x804
#define VIGEM_FN_XUSB_NOTIFY     0xA00   /* IOCTL_XUSB_REQUEST_NOTIFICATION */
#define VIGEM_FN_XUSB_SUBMIT     0xA01   /* IOCTL_XUSB_SUBMIT_REPORT */
#define VIGEM_FN_XUSB_USER_INDEX 0xA02   /* IOCTL_XUSB_GET_USER_INDEX */
#define VIGEM_X360_WIRED         0
#define XUSB_SUBMIT_LEN          20      /* {Size, SerialNo, XUSB_REPORT(12)} */

#define LINK_BUS  L"\\??\\ROOT#PLHVIGEM#0001#{96E42B22-F5E9-42F8-B043-ED0F932F014F}"
#define LINK_PRIV L"\\??\\PlhPad"
#define EVQ 128
#define MAXPEND 8

struct xusb_notify_pkt {
    ULONG Size;
    ULONG SerialNo;
    UCHAR LargeMotor;
    UCHAR SmallMotor;
    UCHAR LedNumber;
    UCHAR Pad;
};
_Static_assert(sizeof(struct xusb_notify_pkt) == 12, "xusb_notify_pkt");

struct target {
    int used;
    ULONG serial;
    PFILE_OBJECT owner;
    UCHAR large_motor;
    UCHAR small_motor;
    UCHAR led;
    int ff_dirty;
};
struct pend_irp { IRP *irp; ULONG serial; };

static DEVICE_OBJECT *g_dev;
static KSPIN_LOCK g_lock;
static struct target g_t[PLH_PAD_SLOTS];
static struct plh_pad_evt g_q[EVQ];
static ULONG g_qh, g_qn;
static struct pend_irp g_pend[MAXPEND];
static LONG g_logn;

static void logf_(const char *fmt, ULONG a, ULONG b, ULONG c, ULONG d)
{
    char buf[160]; UNICODE_STRING name; OBJECT_ATTRIBUTES oa; IO_STATUS_BLOCK iosb; HANDLE h; LARGE_INTEGER off;
    if (InterlockedIncrement(&g_logn) > 400) return;
    RtlInitUnicodeString(&name, L"\\??\\C:\\plh-vigem.log");
    InitializeObjectAttributes(&oa, &name, OBJ_CASE_INSENSITIVE | OBJ_KERNEL_HANDLE, NULL, NULL);
    if (ZwCreateFile(&h, FILE_APPEND_DATA | SYNCHRONIZE, &oa, &iosb, NULL, FILE_ATTRIBUTE_NORMAL, FILE_SHARE_READ,
                     FILE_OPEN_IF, FILE_SYNCHRONOUS_IO_NONALERT, NULL, 0) < 0) return;
    RtlStringCbPrintfA(buf, sizeof buf, fmt, a, b, c, d);
    off.QuadPart = -1;
    ZwWriteFile(h, NULL, NULL, NULL, &iosb, buf, (ULONG)strlen(buf), &off, NULL);
    ZwClose(h);
}

/* Caller holds g_lock. Note: targets are matched by serial only and the private device is open to any
 * process of the prefix; acceptable because the prefix is dedicated to the host. */
static void push(const struct plh_pad_evt *e)
{
    if (g_qn == EVQ) {   /* full: drop the oldest REPORT (a lost PLUG/UNPLUG would desynchronise the relay); if none, drop this one */
        ULONG i;
        for (i = 0; i < g_qn && g_q[(g_qh + i) % EVQ].type != PLH_PAD_EVT_REPORT; i++) ;
        if (i == g_qn) { if (e->type == PLH_PAD_EVT_REPORT) return; i = 0; }
        for (; i + 1 < g_qn; i++) g_q[(g_qh + i) % EVQ] = g_q[(g_qh + i + 1) % EVQ];
        g_qn--;
    }
    g_q[(g_qh + g_qn++) % EVQ] = *e;
}

static int find(ULONG serial)
{
    for (int i = 0; i < PLH_PAD_SLOTS; i++) if (g_t[i].used && g_t[i].serial == serial) return i;
    return -1;
}

static void collect_pend_serial(ULONG serial, IRP **out, int *nc)   /* caller holds g_lock */
{
    for (int k = 0; k < MAXPEND; k++) {
        if (g_pend[k].irp && g_pend[k].serial == serial &&
            IoSetCancelRoutine(g_pend[k].irp, NULL)) {
            out[(*nc)++] = g_pend[k].irp;
            g_pend[k].irp = NULL;
            g_pend[k].serial = 0;
        }
    }
}

static void unplug_slot(int i, IRP **canc, int *nc)   /* caller holds g_lock */
{
    struct plh_pad_evt e = { PLH_PAD_EVT_UNPLUG, (ULONG)i, 0, 0, 0, 0, 0, 0, 0 };
    ULONG serial = g_t[i].serial;
    g_t[i].used = 0;
    g_t[i].serial = 0;
    g_t[i].owner = NULL;
    g_t[i].large_motor = 0;
    g_t[i].small_motor = 0;
    g_t[i].led = 0;
    g_t[i].ff_dirty = 0;
    push(&e);
    collect_pend_serial(serial, canc, nc);
}

static void cancel_pend(DEVICE_OBJECT *d, IRP *irp)
{
    KIRQL irql;
    (void)d;
    IoReleaseCancelSpinLock(irp->CancelIrql);
    KeAcquireSpinLock(&g_lock, &irql);
    for (int i = 0; i < MAXPEND; i++)
        if (g_pend[i].irp == irp) { g_pend[i].irp = NULL; g_pend[i].serial = 0; }
    KeReleaseSpinLock(&g_lock, irql);
    irp->IoStatus.Status = STATUS_CANCELLED; irp->IoStatus.Information = 0;
    IoCompleteRequest(irp, IO_NO_INCREMENT);
}

static void complete(IRP *irp, NTSTATUS st, ULONG_PTR info)
{
    irp->IoStatus.Status = st; irp->IoStatus.Information = info;
    IoCompleteRequest(irp, IO_NO_INCREMENT);
}

static NTSTATUS bus_ioctl(IRP *irp, IO_STACK_LOCATION *s, ULONG code, ULONG_PTR *info)
{
    ULONG fn = (code >> 2) & 0xFFF;
    ULONG inl = s->Parameters.DeviceIoControl.InputBufferLength;
    ULONG outl = s->Parameters.DeviceIoControl.OutputBufferLength;
    ULONG *in = irp->AssociatedIrp.SystemBuffer;
    KIRQL irql;
    NTSTATUS st = STATUS_SUCCESS;

    if ((code & 3) != METHOD_BUFFERED || (inl > 0 && !in) || (outl > 0 && !in))
        return STATUS_INVALID_DEVICE_REQUEST;

    if (fn == VIGEM_FN_VERSION) { logf_("version in=%lu v=%lx %lu %lu\n", inl, inl >= 8 ? in[1] : 0, 0, 0); return st; }
    if (fn == VIGEM_FN_READY) return st;
    if (fn == VIGEM_FN_PLUGIN || fn == VIGEM_FN_UNPLUG) {
        IRP *canc[MAXPEND];
        int nc = 0;
        int i;
        if (inl < 8) return STATUS_INVALID_PARAMETER;
        if (fn == VIGEM_FN_PLUGIN && (inl < 16 || in[2] != VIGEM_X360_WIRED)) {
            logf_("plugin type=%lu\n", inl >= 16 ? in[2] : 99, 0, 0, 0);
            return STATUS_NOT_SUPPORTED;
        }
        KeAcquireSpinLock(&g_lock, &irql);
        i = find(in[1]);
        if (fn == VIGEM_FN_PLUGIN) {
            if (i >= 0) st = STATUS_INVALID_PARAMETER;
            else {
                for (i = 0; i < PLH_PAD_SLOTS && g_t[i].used; i++) ;
                if (i == PLH_PAD_SLOTS) st = STATUS_INSUFFICIENT_RESOURCES;
                else {
                    struct plh_pad_evt e = { PLH_PAD_EVT_PLUG, (ULONG)i, 0, 0, 0, 0, 0, 0, 0 };
                    g_t[i].used = 1; g_t[i].serial = in[1]; g_t[i].owner = s->FileObject;
                    g_t[i].large_motor = 0; g_t[i].small_motor = 0; g_t[i].led = (UCHAR)i; g_t[i].ff_dirty = 0;
                    push(&e);
                }
            }
        } else if (i < 0) {
            st = STATUS_DEVICE_DOES_NOT_EXIST;
        } else if (g_t[i].owner != s->FileObject) {
            st = STATUS_ACCESS_DENIED;
        } else {
            unplug_slot(i, canc, &nc);
        }
        KeReleaseSpinLock(&g_lock, irql);
        while (nc) complete(canc[--nc], STATUS_CANCELLED, 0);
        return st;
    }
    /* XUSB report submit (20 bytes, Size == 20) ... */
    if (inl == XUSB_SUBMIT_LEN && in[0] == XUSB_SUBMIT_LEN) {
        struct plh_pad_evt e; int i;
        const uint8_t *r = (const uint8_t *)&in[2];
        KeAcquireSpinLock(&g_lock, &irql);
        i = find(in[1]);
        if (i < 0) st = STATUS_DEVICE_DOES_NOT_EXIST;
        else if (g_t[i].owner != s->FileObject) st = STATUS_ACCESS_DENIED;
        else {
            e.type = PLH_PAD_EVT_REPORT; e.slot = (ULONG)i;
            e.buttons = *(const uint16_t *)r; e.lt = r[2]; e.rt = r[3];
            e.lx = *(const int16_t *)(r + 4); e.ly = *(const int16_t *)(r + 6);
            e.rx = *(const int16_t *)(r + 8); e.ry = *(const int16_t *)(r + 10);
            push(&e);
        }
        KeReleaseSpinLock(&g_lock, irql);
        return st;
    }
    /* IOCTL_XUSB_GET_USER_INDEX: complete synchronously with 12-byte {Size, SerialNo, UserIndex}. */
    if (fn == VIGEM_FN_XUSB_USER_INDEX) {
        if (inl < 8) return STATUS_INVALID_PARAMETER;
        if (outl < 12) return STATUS_BUFFER_TOO_SMALL;
        ULONG serial = in[1];
        KeAcquireSpinLock(&g_lock, &irql);
        int i = find(serial);
        if (i < 0) st = STATUS_DEVICE_DOES_NOT_EXIST;
        else if (g_t[i].owner != s->FileObject) st = STATUS_ACCESS_DENIED;
        else {
            in[0] = 12;
            in[1] = serial;
            in[2] = (ULONG)i;
            *info = 12;
        }
        KeReleaseSpinLock(&g_lock, irql);
        return st;
    }
    /* IOCTL_XUSB_REQUEST_NOTIFICATION: waits for host-to-device data (rumble / LED).
     * If new FF data arrived while no IRP was pending, complete immediately; otherwise pend. */
    if (fn == VIGEM_FN_XUSB_NOTIFY) {
        if (inl < 8) return STATUS_INVALID_PARAMETER;
        if (outl < sizeof(struct xusb_notify_pkt)) return STATUS_BUFFER_TOO_SMALL;
        ULONG serial = in[1];
        int slot = -1;
        KeAcquireSpinLock(&g_lock, &irql);
        int ti = find(serial);
        if (ti < 0) {
            KeReleaseSpinLock(&g_lock, irql);
            return STATUS_DEVICE_DOES_NOT_EXIST;
        }
        if (g_t[ti].owner != s->FileObject) {
            KeReleaseSpinLock(&g_lock, irql);
            return STATUS_ACCESS_DENIED;
        }
        if (g_t[ti].ff_dirty) {
            struct xusb_notify_pkt *pkt = (struct xusb_notify_pkt *)in;
            pkt->Size = sizeof(*pkt);
            pkt->SerialNo = serial;
            pkt->LargeMotor = g_t[ti].large_motor;
            pkt->SmallMotor = g_t[ti].small_motor;
            pkt->LedNumber = g_t[ti].led;
            pkt->Pad = 0;
            g_t[ti].ff_dirty = 0;
            *info = sizeof(*pkt);
            KeReleaseSpinLock(&g_lock, irql);
            return STATUS_SUCCESS;
        }
        for (int k = 0; k < MAXPEND; k++) if (!g_pend[k].irp) { slot = k; break; }
        if (slot < 0) {
            KeReleaseSpinLock(&g_lock, irql);
            return STATUS_INSUFFICIENT_RESOURCES;
        }
        g_pend[slot].irp = irp;
        g_pend[slot].serial = serial;
        IoMarkIrpPending(irp);
        IoSetCancelRoutine(irp, cancel_pend);
        if (irp->Cancel && IoSetCancelRoutine(irp, NULL)) {
            g_pend[slot].irp = NULL;
            g_pend[slot].serial = 0;
            KeReleaseSpinLock(&g_lock, irql);
            complete(irp, STATUS_CANCELLED, 0);
            return STATUS_PENDING;
        }
        KeReleaseSpinLock(&g_lock, irql);
        return STATUS_PENDING;
    }
    logf_("unhandled ioctl %lx in=%lu out=%lu\n", code, inl, outl, 0);
    return STATUS_SUCCESS;
}

static NTSTATUS dispatch(DEVICE_OBJECT *dev, IRP *irp)
{
    IO_STACK_LOCATION *s = IoGetCurrentIrpStackLocation(irp);
    NTSTATUS st = STATUS_SUCCESS;
    ULONG_PTR info = 0;
    KIRQL irql;
    (void)dev;

    switch (s->MajorFunction) {
    case IRP_MJ_DEVICE_CONTROL: {
        ULONG code = s->Parameters.DeviceIoControl.IoControlCode;
        if (code == IOCTL_PLH_PAD_GET_EVENTS) {
            ULONG max = s->Parameters.DeviceIoControl.OutputBufferLength / sizeof(struct plh_pad_evt), n = 0;
            struct plh_pad_evt *out = irp->AssociatedIrp.SystemBuffer;
            if (max > 0 && !out) { st = STATUS_INVALID_DEVICE_REQUEST; break; }
            KeAcquireSpinLock(&g_lock, &irql);
            while (n < max && g_qn) { out[n++] = g_q[g_qh]; g_qh = (g_qh + 1) % EVQ; g_qn--; }
            KeReleaseSpinLock(&g_lock, irql);
            info = n * sizeof(struct plh_pad_evt);
        } else if (code == IOCTL_PLH_PAD_SET_FF) {
            ULONG inl = s->Parameters.DeviceIoControl.InputBufferLength;
            const struct plh_pad_ff_req *in_req = irp->AssociatedIrp.SystemBuffer;
            if (inl < sizeof(struct plh_pad_ff_req) || !in_req) {
                st = STATUS_INVALID_PARAMETER;
                break;
            }
            struct plh_pad_ff_req req = *in_req;
            if (req.index >= PLH_PAD_SLOTS) {
                st = STATUS_INVALID_PARAMETER;
                break;
            }
            IRP *notify_irp = NULL;
            KeAcquireSpinLock(&g_lock, &irql);
            if (!g_t[req.index].used) {
                st = STATUS_DEVICE_DOES_NOT_EXIST;
            } else {
                ULONG serial = g_t[req.index].serial;
                g_t[req.index].large_motor = req.large_motor;
                g_t[req.index].small_motor = req.small_motor;
                g_t[req.index].led = req.led;
                for (int k = 0; k < MAXPEND; k++) {
                    if (g_pend[k].irp && g_pend[k].serial == serial &&
                        IoSetCancelRoutine(g_pend[k].irp, NULL)) {
                        notify_irp = g_pend[k].irp;
                        g_pend[k].irp = NULL;
                        g_pend[k].serial = 0;
                        break;
                    }
                }
                if (notify_irp) {
                    struct xusb_notify_pkt *pkt = (struct xusb_notify_pkt *)notify_irp->AssociatedIrp.SystemBuffer;
                    pkt->Size = sizeof(*pkt);
                    pkt->SerialNo = serial;
                    pkt->LargeMotor = req.large_motor;
                    pkt->SmallMotor = req.small_motor;
                    pkt->LedNumber = req.led;
                    pkt->Pad = 0;
                    g_t[req.index].ff_dirty = 0;
                } else {
                    g_t[req.index].ff_dirty = 1;
                }
            }
            KeReleaseSpinLock(&g_lock, irql);
            if (notify_irp) complete(notify_irp, STATUS_SUCCESS, sizeof(struct xusb_notify_pkt));
        } else if (((code >> 16) & 0xFFFF) == VIGEM_DEVTYPE) {
            st = bus_ioctl(irp, s, code, &info);
            if (st == STATUS_PENDING) return st;
        } else st = STATUS_INVALID_DEVICE_REQUEST;
        break;
    }
    case IRP_MJ_CLEANUP:     /* handle closed (Wine may only send CLOSE): free this client's targets and cancel its waits */
    case IRP_MJ_CLOSE: {
        IRP *c[MAXPEND]; int nc = 0;
        KeAcquireSpinLock(&g_lock, &irql);
        for (int i = 0; i < PLH_PAD_SLOTS; i++)
            if (g_t[i].used && g_t[i].owner == s->FileObject) unplug_slot(i, c, &nc);
        for (int k = 0; k < MAXPEND; k++)
            if (g_pend[k].irp && IoGetCurrentIrpStackLocation(g_pend[k].irp)->FileObject == s->FileObject &&
                IoSetCancelRoutine(g_pend[k].irp, NULL)) {
                c[nc++] = g_pend[k].irp;
                g_pend[k].irp = NULL;
                g_pend[k].serial = 0;
            }
        KeReleaseSpinLock(&g_lock, irql);
        while (nc) complete(c[--nc], STATUS_CANCELLED, 0);
        break;
    }
    default: break;   /* CREATE / CLOSE: succeed */
    }
    complete(irp, st, info);
    return st;
}

static void unload(DRIVER_OBJECT *drv)
{
    IRP *c[MAXPEND];
    int nc = 0;
    KIRQL irql;
    UNICODE_STRING l1, l2;

    KeAcquireSpinLock(&g_lock, &irql);
    for (int k = 0; k < MAXPEND; k++) {
        if (g_pend[k].irp && IoSetCancelRoutine(g_pend[k].irp, NULL)) {
            c[nc++] = g_pend[k].irp;
            g_pend[k].irp = NULL;
            g_pend[k].serial = 0;
        }
    }
    KeReleaseSpinLock(&g_lock, irql);
    while (nc) complete(c[--nc], STATUS_CANCELLED, 0);

    RtlInitUnicodeString(&l1, LINK_BUS); RtlInitUnicodeString(&l2, LINK_PRIV);
    IoDeleteSymbolicLink(&l1); IoDeleteSymbolicLink(&l2);
    IoDeleteDevice(drv->DeviceObject);
}

NTSTATUS WINAPI DriverEntry(DRIVER_OBJECT *drv, UNICODE_STRING *reg)
{
    UNICODE_STRING dev, l1, l2;
    NTSTATUS st;
    (void)reg;
    KeInitializeSpinLock(&g_lock);
    RtlInitUnicodeString(&dev, L"\\Device\\PlhVigem");
    RtlInitUnicodeString(&l1, LINK_BUS); RtlInitUnicodeString(&l2, LINK_PRIV);
    st = IoCreateDevice(drv, 0, &dev, FILE_DEVICE_BUS_EXTENDER, FILE_DEVICE_SECURE_OPEN, FALSE, &g_dev);
    if (st < 0) return st;
    if ((st = IoCreateSymbolicLink(&l1, &dev)) < 0) {
        IoDeleteDevice(g_dev);
        return st;
    }
    if ((st = IoCreateSymbolicLink(&l2, &dev)) < 0) {
        IoDeleteSymbolicLink(&l1);
        IoDeleteDevice(g_dev);
        return st;
    }
    for (int i = 0; i <= IRP_MJ_MAXIMUM_FUNCTION; i++) drv->MajorFunction[i] = dispatch;
    drv->DriverUnload = unload;
    g_dev->Flags |= DO_BUFFERED_IO;
    g_dev->Flags &= ~DO_DEVICE_INITIALIZING;
    return STATUS_SUCCESS;
}
