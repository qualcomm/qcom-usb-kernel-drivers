/*====*====*====*====*====*====*====*====*====*====*====*====*====*====*====*

                          Q C L O G . H

GENERAL DESCRIPTION
    Always-on kernel text log sink - the primary debugging artifact for the
    wdfserial driver (the .etl is secondary).

    Lines go to \SystemRoot\System32\LogFiles\QCUSB\qcwdfserial_critical_NNNNNN.log
    and are mirrored to WPP/ETW. Content:
      - FORCE/CRITICAL/ERROR events and INFO lifecycle/control-plane events
      - every SET-type serial IOCTL decoded (back-to-back repeats collapsed)
      - per-port flow history: last QCLOG_HIST_DEPTH events (open/close,
        IOCTLs, read/write requests and how they completed, thread events,
        URBs with the first QCLOG_HIST_DATA payload bytes). Recorded in
        binary, decoded only when dumped: on every close and on failures.
      - periodic per-port stats line while the port is open

    Usage (callable at IRQL <= DISPATCH_LEVEL):
        QCLOG_ERROR(pDevContext, QCSER_DBG_MASK_READ, "read failed status: 0x%x", status);

    Format-string rules: no %ws/%S/%wZ/%C (Unicode conversion requires
    PASSIVE_LEVEL) and no floating point. The port name is added
    automatically from pDevContext.

    Copyright (c) Qualcomm Technologies, Inc. and/or its subsidiaries.
    SPDX-License-Identifier: BSD-3-Clause

*====*====*====*====*====*====*====*====*====*====*====*====*====*====*====*/

#ifndef QCLOG_H
#define QCLOG_H

#include "QCMAIN.h"

#define QCLOG_LINE_MAX          384                 // bytes per text line incl. CRLF
#define QCLOG_MAX_QUEUED        1024                // bound on queued records (memory cap)
#define QCLOG_MAX_FILE_SIZE     (10 * 1024 * 1024)  // rotate after 10 MB
#define QCLOG_MAX_FILES         10                  // keep newest 10 files (100 MB cap)
#define QCLOG_DUMP_MIN_GAP_MS   10000               // per-port history dump rate limit
#define QCLOG_STATS_PERIOD_MS   60000               // periodic stats line while port is open
#define QCLOG_WATCH_PERIOD_MS   1000                // stall checks while port is open
#define QCLOG_STALL_MS          5000                // no-response / stuck-write / no-read-URB threshold

// On-demand history + stats dump (no buffers). Function number checked unused in src\windows.
#define IOCTL_QCSER_LOG_DUMP    CTL_CODE(FILE_DEVICE_UNKNOWN, 2048 + 1310, METHOD_BUFFERED, FILE_ANY_ACCESS)

NTSTATUS QCLOG_Initialize(VOID);
VOID     QCLOG_Uninitialize(VOID);

VOID QCLOG_Write
(
    _In_opt_ PDEVICE_CONTEXT pDevContext,
    _In_     ULONG           Mask,
    _In_     ULONG           Level,
    _In_z_   PCSTR           Function,
    _In_     ULONG           Line,
    _In_z_ _Printf_format_string_ PCSTR Format,
    ...
);

// UTF-16 buffer -> printable ASCII for use with "%s" (non-ASCII -> '?'). Stops at NUL or SrcBytes.
// Returns Out so it can be used inline. Callable at IRQL <= DISPATCH_LEVEL.
PCSTR QCLOG_WideToAscii
(
    _In_reads_bytes_opt_(SrcBytes) PCWSTR Src,
    _In_ ULONG                            SrcBytes,
    _Out_writes_z_(OutLen) PCHAR          Out,
    _In_ ULONG                            OutLen
);

// Record one transfer into the port history ring. Lock-free, no formatting. IRQL <= DISPATCH_LEVEL.
VOID QCLOG_RecordPacket
(
    _In_ PDEVICE_CONTEXT          pDevContext,
    _In_ UCHAR                    Dir,
    _In_ NTSTATUS                 Status,
    _In_ ULONG                    UsbdStatus,
    _In_ ULONG                    Length,
    _In_reads_bytes_opt_(Length) const VOID *Data
);

// Record one flow event (open/close, IOCTL, read/write request, thread event...). Lock-free,
// no formatting; decoded to text only when the ring is dumped. IRQL <= DISPATCH_LEVEL.
VOID QCLOG_RecordEvent
(
    _In_opt_ PDEVICE_CONTEXT pDevContext,
    _In_     USHORT          Code,
    _In_opt_ WDFREQUEST      Request,
    _In_     NTSTATUS        Status,
    _In_     ULONG           A,
    _In_     ULONG           B,
    _In_     ULONG           C,
    _In_     ULONG           D
);

// Record a GET-type (polled) IOCTL with its returned values. Identical back-to-back polls are
// folded into one ring slot with a repeat count. Sequential IOCTL queue only.
VOID QCLOG_RecordPoll
(
    _In_     PDEVICE_CONTEXT pDevContext,
    _In_     ULONG           Code,
    _In_opt_ WDFREQUEST      Request,
    _In_     NTSTATUS        Status,
    _In_     ULONG           Info,
    _In_     ULONG           V1,
    _In_     ULONG           V2
);

// Snapshot the history ring and queue it for formatting by the worker. Rate limited per port
// unless Force is TRUE. IRQL <= DISPATCH_LEVEL.
VOID QCLOG_DumpHistory
(
    _In_   PDEVICE_CONTEXT pDevContext,
    _In_z_ PCSTR           Reason,
    _In_   BOOLEAN         Force
);

// Emit one stats line for the port. IRQL <= DISPATCH_LEVEL.
VOID QCLOG_StatsLine(_In_ PDEVICE_CONTEXT pDevContext, _In_z_ PCSTR Reason);

// Write could not be submitted to USB (pipe missing, buffer/format/send failure). IRQL <= DISPATCH_LEVEL.
VOID QCLOG_NoteTxSendFail
(
    _In_     PDEVICE_CONTEXT pDevContext,
    _In_opt_ WDFREQUEST      Request,
    _In_z_   PCSTR           Step,
    _In_     NTSTATUS        Status,
    _In_     ULONG           Length,
    _In_     BOOLEAN         RecordEvent
);

// Write URB completion: timeout/failure lines and "device not responding" tracking. IRQL <= DISPATCH_LEVEL.
VOID QCLOG_NoteTxComplete
(
    _In_ PDEVICE_CONTEXT pDevContext,
    _In_ LONGLONG        SendQpc,
    _In_ ULONG           TimeoutMs,
    _In_ NTSTATUS        Status,
    _In_ ULONG           UsbdStatus,
    _In_ ULONG           Length
);

// Report collapsed control-line repeats (call before a different control line is written).
VOID QCLOG_FlushControlRepeat(_In_ PDEVICE_CONTEXT pDevContext);

// Port lifecycle hooks (PASSIVE_LEVEL).
NTSTATUS QCLOG_PortInit(_In_ PDEVICE_CONTEXT pDevContext);   // after WdfDeviceCreate; creates stats timer
VOID     QCLOG_PortOpen(_In_ PDEVICE_CONTEXT pDevContext);
VOID     QCLOG_PortClose(_In_ PDEVICE_CONTEXT pDevContext);

// Track a running peak without locks.
__forceinline VOID QCLOG_UpdatePeak(_Inout_ ULONG volatile *Peak, _In_ ULONG Value)
{
    ULONG cur = *Peak;
    while (Value > cur)
    {
        ULONG prev = (ULONG)InterlockedCompareExchange((LONG volatile *)Peak, (LONG)Value, (LONG)cur);
        if (prev == cur)
        {
            break;
        }
        cur = prev;
    }
}

#define QCLOG_CRITICAL(ctx, mask, fmt, ...) \
    QCLOG_Write((ctx), (mask), QCSER_DBG_LEVEL_CRITICAL, __FUNCTION__, __LINE__, fmt, __VA_ARGS__)

#define QCLOG_ERROR(ctx, mask, fmt, ...) \
    QCLOG_Write((ctx), (mask), QCSER_DBG_LEVEL_ERROR, __FUNCTION__, __LINE__, fmt, __VA_ARGS__)

#define QCLOG_INFO(ctx, mask, fmt, ...) \
    QCLOG_Write((ctx), (mask), QCSER_DBG_LEVEL_INFO, __FUNCTION__, __LINE__, fmt, __VA_ARGS__)

#endif // QCLOG_H
