/*====*====*====*====*====*====*====*====*====*====*====*====*====*====*====*

                          Q C L O G . C

GENERAL DESCRIPTION
    Always-on kernel text log sink (see QCLOG.h).

    Producers (any IRQL <= DISPATCH_LEVEL) format a complete text line at
    submission into a lookaside entry and append it to a FIFO under a spin
    lock. Flow and packet events are recorded in binary into a per-port
    lock-free ring and are only decoded to text (by the PASSIVE_LEVEL worker)
    when the ring is dumped. Producers never block and never touch the file
    system.

    Hardening:
      - line formatted at submission; no caller pointers are retained
      - bounded queue; overflow is counted and reported inline
      - EX_RUNDOWN_REF guards producers against teardown
      - fixed admin-only directory under System32\LogFiles (no registry/user
        controlled path); a reparse-point directory is refused
      - kernel handles only; deferred open with retry (volume may not be ready)
      - event ring is lock-free; torn slots are detected and skipped

    Copyright (c) Qualcomm Technologies, Inc. and/or its subsidiaries.
    SPDX-License-Identifier: BSD-3-Clause

*====*====*====*====*====*====*====*====*====*====*====*====*====*====*====*/

#include "QCMAIN.h"
#include "QCLOG.h"

#ifdef EVENT_TRACING
#include "QCWPP.h"
#include "QCLOG.tmh"
#endif

#ifndef _NTIFS_
// ntifs.h declarations needed here; QCMAIN.h pulls ntddk.h so ntifs.h can't be included after it
typedef struct _FILE_NAMES_INFORMATION
{
    ULONG NextEntryOffset;
    ULONG FileIndex;
    ULONG FileNameLength;
    WCHAR FileName[1];
} FILE_NAMES_INFORMATION, *PFILE_NAMES_INFORMATION;

NTSYSAPI NTSTATUS NTAPI ZwQueryDirectoryFile
(
    _In_ HANDLE FileHandle,
    _In_opt_ HANDLE Event,
    _In_opt_ PIO_APC_ROUTINE ApcRoutine,
    _In_opt_ PVOID ApcContext,
    _Out_ PIO_STATUS_BLOCK IoStatusBlock,
    _Out_writes_bytes_(Length) PVOID FileInformation,
    _In_ ULONG Length,
    _In_ FILE_INFORMATION_CLASS FileInformationClass,
    _In_ BOOLEAN ReturnSingleEntry,
    _In_opt_ PUNICODE_STRING FileName,
    _In_ BOOLEAN RestartScan
);

NTSYSAPI NTSTATUS NTAPI ZwDeleteFile(_In_ POBJECT_ATTRIBUTES ObjectAttributes);

NTSYSAPI NTSTATUS NTAPI RtlCreateAcl(_Out_writes_bytes_(AclLength) PACL Acl, _In_ ULONG AclLength, _In_ ULONG AclRevision);

NTSYSAPI NTSTATUS NTAPI RtlAddAccessAllowedAceEx
(
    _Inout_ PACL      Acl,
    _In_ ULONG        AceRevision,
    _In_ ULONG        AceFlags,
    _In_ ACCESS_MASK  AccessMask,
    _In_ PSID         Sid
);
#endif

// standard 16550 modem status register bits (same values as the driver's serial headers)
#ifndef SERIAL_MSR_CTS
#define SERIAL_MSR_CTS      0x10
#define SERIAL_MSR_DSR      0x20
#define SERIAL_MSR_RI       0x40
#define SERIAL_MSR_DCD      0x80
#endif

#define QCLOG_TAG           'goLQ'
#define QCLOG_DIR_PATH      L"\\SystemRoot\\System32\\LogFiles\\QCUSB"
#define QCLOG_FILE_PREFIX   L"qcwdfserial_critical_"
#define QCLOG_FILE_MASK     L"qcwdfserial_critical_*.log"
#define QCLOG_RETRY_MS      1000

// log directory DACL: SYSTEM + Administrators full access, inherited by the log files
#define QCLOG_ACL_REVISION  2
#define QCLOG_ACE_INHERIT   0x03    // OBJECT_INHERIT_ACE | CONTAINER_INHERIT_ACE
#ifndef SE_DACL_PROTECTED
#define SE_DACL_PROTECTED   0x1000
#endif

// absolute-format security descriptor (same layout as ntifs.h SECURITY_DESCRIPTOR, not declared by ntddk.h)
typedef struct _QCLOG_SD
{
    UCHAR  Revision;
    UCHAR  Sbz1;
    USHORT Control;
    PSID   Owner;
    PSID   Group;
    PACL   Sacl;
    PACL   Dacl;
} QCLOG_SD;

// Snapshot of one port's event ring, decoded by the worker
typedef struct _QCLOG_HIST_SNAP
{
    LONGLONG      SnapQpc;
    LONGLONG      Freq;
    LARGE_INTEGER SnapLocalTime;    // local wall time matching SnapQpc
    ULONG         Count;
    CHAR          Port[16];
    QCLOG_EVT     Evt[QCLOG_HIST_DEPTH];
} QCLOG_HIST_SNAP, *PQCLOG_HIST_SNAP;

typedef struct _QCLOG_ENTRY
{
    LIST_ENTRY       Link;
    ULONG            Length;
    PQCLOG_HIST_SNAP Hist;          // optional snapshot written after Text
    CHAR             Text[QCLOG_LINE_MAX];
} QCLOG_ENTRY, *PQCLOG_ENTRY;

typedef struct _QCLOG_CONTEXT
{
    volatile LONG     Initialized;
    volatile LONG     Stop;
    volatile LONG     Dropped;
    LONG              Queued;
    KSPIN_LOCK        Lock;
    LIST_ENTRY        Queue;
    KEVENT            WorkEvent;
    EX_RUNDOWN_REF    Rundown;
    LOOKASIDE_LIST_EX Lookaside;
    PKTHREAD          Thread;
    // worker-thread-only state
    HANDLE            Dir;
    HANDLE            File;
    ULONG             FileIndex;
    ULONGLONG         FileSize;
    BOOLEAN           Disabled;     // permanent failure (e.g. reparse point)
} QCLOG_CONTEXT;

static QCLOG_CONTEXT gQcLog;

static const PCSTR gQcLogLevelName[] =
{
    "FORCE", "CRITICAL", "ERROR", "INFO", "DETAIL", "TRACE", "VERBOSE"
};

static const PCSTR gQcLogDirName[]   = { "?", "RX", "TX", "INT", "ZLP" };
static const PCSTR gQcLogPipeName[]  = { "?", "bulk IN", "bulk OUT", "interrupt IN" };
static const PCSTR gQcLogRdPath[]    = { "ring", "no-wait (no data)", "RI gap timer", "timeout" };
static const PCSTR gQcLogRdThread[]  =
{
    "DEVICE_REMOVE", "REQUEST_ARRIVE", "FILE_CREATE", "FILE_CLOSE", "CLEAR_BUFFER", "SESSION_TOTAL_SET",
    "D0_EXIT", "D0_ENTRY", "REQUEST_TIMEOUT", "REQUEST_COMPLETION", "SCAN_WAIT_MASK"
};
static const PCSTR gQcLogWtThread[]  = { "DEVICE_REMOVE", "REQUEST_ARRIVE", "FILE_CLOSE", "PURGE" };
static const PCSTR gQcLogIntThread[] = { "COMPLETION", "START_SERVICE", "STOP_SERVICE", "D0_ENTRY", "D0_EXIT", "LPC" };

#define QCLOG_NAME(tbl, i) (((ULONG)(i) < RTL_NUMBER_OF(tbl)) ? (tbl)[(i)] : "?")

KSTART_ROUTINE QcLogWorker;
EVT_WDF_TIMER  QcLogStatsTimer;

/****************************************************************************
 * Copy a wide port name to ASCII without Unicode conversion (DISPATCH-safe).
 ****************************************************************************/
static VOID QcLogPortName(PDEVICE_CONTEXT pDevContext, PCHAR Out, ULONG OutLen)
{
    ULONG i = 0;

    if ((pDevContext != NULL) && (pDevContext->PortName != NULL))
    {
        for (; (i + 1 < OutLen) && (pDevContext->PortName[i] != 0); i++)
        {
            WCHAR c = pDevContext->PortName[i];
            Out[i] = (c < 0x80) ? (CHAR)c : '?';
        }
    }
    if (i == 0 && OutLen > 1)
    {
        Out[i++] = '-';
    }
    Out[i] = 0;
}

/****************************************************************************
 * QCLOG_WideToAscii - UTF-16 to printable ASCII, no RtlUnicode* (DISPATCH-safe).
 ****************************************************************************/
PCSTR QCLOG_WideToAscii(PCWSTR Src, ULONG SrcBytes, PCHAR Out, ULONG OutLen)
{
    ULONG i = 0;
    ULONG chars = SrcBytes / sizeof(WCHAR);

    if ((Out == NULL) || (OutLen == 0))
    {
        return "";
    }
    if (Src != NULL)
    {
        for (; (i + 1 < OutLen) && (i < chars) && (Src[i] != 0); i++)
        {
            WCHAR c = Src[i];
            Out[i] = ((c >= 0x20) && (c < 0x7F)) ? (CHAR)c : '?';
        }
    }
    Out[i] = 0;
    return Out;
}

/****************************************************************************
 * Producer helpers - caller holds rundown protection. IRQL <= DISPATCH_LEVEL.
 ****************************************************************************/
static PQCLOG_ENTRY QcLogFormatV
(
    PDEVICE_CONTEXT pDevContext,
    ULONG           Mask,
    ULONG           Level,
    PCSTR           Function,
    ULONG           Line,
    PCSTR           Format,
    va_list         Args
)
{
    PQCLOG_ENTRY   entry;
    LARGE_INTEGER  sysTime, localTime, qpc;
    TIME_FIELDS    tf;
    CHAR           port[16];
    PSTR           cursor;
    size_t         remaining;

    if (InterlockedCompareExchange(&gQcLog.Queued, 0, 0) >= QCLOG_MAX_QUEUED)
    {
        InterlockedIncrement(&gQcLog.Dropped);
        return NULL;
    }

    entry = (PQCLOG_ENTRY)ExAllocateFromLookasideListEx(&gQcLog.Lookaside);
    if (entry == NULL)
    {
        InterlockedIncrement(&gQcLog.Dropped);
        return NULL;
    }
    entry->Hist = NULL;

    KeQuerySystemTimePrecise(&sysTime);
    ExSystemTimeToLocalTime(&sysTime, &localTime);
    RtlTimeToTimeFields(&localTime, &tf);
    qpc = KeQueryPerformanceCounter(NULL);
    QcLogPortName(pDevContext, port, sizeof(port));

    // header; reserve 2 bytes for the trailing CRLF
    cursor = entry->Text;
    remaining = QCLOG_LINE_MAX - 2;
    RtlStringCbPrintfExA
    (
        cursor, remaining, &cursor, &remaining, STRSAFE_IGNORE_NULLS,
        "[%04u-%02u-%02u %02u:%02u:%02u.%03u] [%I64u] [%-8s] [0x%08X] [%s] [irql:%u cpu:%u pid:%x tid:%x] %s:%u ",
        tf.Year, tf.Month, tf.Day, tf.Hour, tf.Minute, tf.Second, tf.Milliseconds,
        qpc.QuadPart,
        (Level < RTL_NUMBER_OF(gQcLogLevelName)) ? gQcLogLevelName[Level] : "?",
        Mask, port,
        (ULONG)KeGetCurrentIrql(), KeGetCurrentProcessorNumberEx(NULL),
        (ULONG)(ULONG_PTR)PsGetCurrentProcessId(),
        (ULONG)(ULONG_PTR)PsGetCurrentThreadId(),
        Function, Line
    );

    RtlStringCbVPrintfExA(cursor, remaining, &cursor, &remaining, STRSAFE_IGNORE_NULLS, Format, Args);

    // strip any trailing newline(s) the caller supplied
    while ((cursor > entry->Text) && ((cursor[-1] == '\n') || (cursor[-1] == '\r')))
    {
        *--cursor = 0;
    }

#ifdef EVENT_TRACING
    // also emit to WPP/ETW so the line reaches the .etl
    QCSER_DbgPrintG(Mask, Level, ("%s", entry->Text));
#endif

    cursor[0] = '\r';
    cursor[1] = '\n';
    entry->Length = (ULONG)(cursor + 2 - entry->Text);
    return entry;
}

static PQCLOG_ENTRY QcLogFormat
(
    PDEVICE_CONTEXT pDevContext,
    ULONG           Mask,
    ULONG           Level,
    PCSTR           Function,
    ULONG           Line,
    PCSTR           Format,
    ...
)
{
    PQCLOG_ENTRY entry;
    va_list      args;

    va_start(args, Format);
    entry = QcLogFormatV(pDevContext, Mask, Level, Function, Line, Format, args);
    va_end(args);
    return entry;
}

static VOID QcLogEnqueue(PQCLOG_ENTRY Entry)
{
    KIRQL   oldIrql;
    BOOLEAN wasEmpty;

    KeAcquireSpinLock(&gQcLog.Lock, &oldIrql);
    wasEmpty = IsListEmpty(&gQcLog.Queue);
    InsertTailList(&gQcLog.Queue, &Entry->Link);
    gQcLog.Queued++;
    KeReleaseSpinLock(&gQcLog.Lock, oldIrql);

    if (wasEmpty)
    {
        KeSetEvent(&gQcLog.WorkEvent, IO_NO_INCREMENT, FALSE);
    }
}

/****************************************************************************
 * QCLOG_Write - format one line and queue it. IRQL <= DISPATCH_LEVEL.
 ****************************************************************************/
_IRQL_requires_max_(DISPATCH_LEVEL)
VOID QCLOG_Write
(
    PDEVICE_CONTEXT pDevContext,
    ULONG           Mask,
    ULONG           Level,
    PCSTR           Function,
    ULONG           Line,
    PCSTR           Format,
    ...
)
{
    PQCLOG_ENTRY entry;
    va_list      args;

    if (InterlockedCompareExchange(&gQcLog.Initialized, 0, 0) == 0)
    {
        return;
    }
    if (!ExAcquireRundownProtection(&gQcLog.Rundown))
    {
        return;  // teardown in progress
    }

    va_start(args, Format);
    entry = QcLogFormatV(pDevContext, Mask, Level, Function, Line, Format, args);
    va_end(args);
    if (entry != NULL)
    {
        QcLogEnqueue(entry);
    }

    ExReleaseRundownProtection(&gQcLog.Rundown);
}

/****************************************************************************
 * Event ring slot protocol: the writer claims a sequence, sets Seq to 0 (in
 * progress), fills the slot, then sets Seq to seq+1. A reader accepts slot s
 * only if Seq == s+1 both before and after copying it.
 ****************************************************************************/
static PQCLOG_EVT QcLogSlotBegin(PDEVICE_CONTEXT pDevContext, PULONG Seq)
{
    ULONG      seq = (ULONG)InterlockedIncrement(&pDevContext->LogHistIdx) - 1;
    PQCLOG_EVT slot = &pDevContext->LogHist[seq & (QCLOG_HIST_DEPTH - 1)];

    *(volatile ULONG *)&slot->Seq = 0;
    KeMemoryBarrier();
    slot->Qpc = KeQueryPerformanceCounter(NULL).QuadPart;
    *Seq = seq;
    return slot;
}

static __forceinline VOID QcLogSlotEnd(PQCLOG_EVT Slot, ULONG Seq)
{
    KeMemoryBarrier();
    *(volatile ULONG *)&Slot->Seq = Seq + 1;
}

// milliseconds from QPC value From to To
static ULONG QcLogMs(LONGLONG From, LONGLONG To, LONGLONG Freq)
{
    return ((Freq > 0) && (To > From)) ? (ULONG)(((To - From) * 1000) / Freq) : 0;
}

/****************************************************************************
 * Write-failure episode fold. While an episode is active (first failure
 * already reported with a dump), the repeating retry traffic - identical
 * failed writes, their re-submissions, write-thread wake-ups and idle read
 * timeouts - is counted instead of recorded. The counts are written as one
 * QCLOG_EV_TX_EPISODE slot just before the next event that does not fit the
 * pattern, before any dump and when writes recover. Any thread; interlocked.
 ****************************************************************************/
static VOID QcLogEpFlush(PDEVICE_CONTEXT pDevContext)
{
    LONG          tx, wr, rd, wt;
    LONG64        start, last;
    LARGE_INTEGER freq;
    PQCLOG_EVT    slot;
    ULONG         seq;

    if (InterlockedExchange(&pDevContext->LogEpPending, 0) == 0)
    {
        return;
    }
    tx = InterlockedExchange(&pDevContext->LogEpTxFolded, 0);
    wr = InterlockedExchange(&pDevContext->LogEpWrFolded, 0);
    rd = InterlockedExchange(&pDevContext->LogEpRdFolded, 0);
    wt = InterlockedExchange(&pDevContext->LogEpWtFolded, 0);
    start = InterlockedExchange64(&pDevContext->LogEpFoldStartQpc, 0);
    last = InterlockedExchange64(&pDevContext->LogEpFoldLastQpc, 0);
    if ((tx | wr | rd | wt) == 0)
    {
        return;  // only content-free wake-ups were swallowed
    }
    KeQueryPerformanceCounter(&freq);
    slot = QcLogSlotBegin(pDevContext, &seq);
    slot->Code = QCLOG_EV_TX_EPISODE;
    slot->CapLen = 0;
    slot->Status = pDevContext->LogEpStatus;
    if (last == 0)
    {
        last = slot->Qpc;
    }
    slot->Req = QcLogMs(last, slot->Qpc, freq.QuadPart);   // ms from the last folded event to this entry
    slot->A = (ULONG)tx;
    slot->B = (ULONG)wr;
    slot->u.V[0] = (ULONG)rd;
    slot->u.V[1] = (ULONG)wt;
    slot->u.V[2] = (start != 0) ? QcLogMs(start, last, freq.QuadPart) : 0;    // first to last folded event
    slot->u.V[3] = pDevContext->LogEpLen;
    QcLogSlotEnd(slot, seq);
}

// TRUE if the event was folded into the episode counts; otherwise pending counts are flushed first.
static BOOLEAN QcLogEpFold
(
    PDEVICE_CONTEXT pDevContext,
    USHORT          Code,
    NTSTATUS        Status,
    ULONG           A,
    ULONG           B,
    ULONG           C,
    ULONG           D,
    const VOID     *Data,
    ULONG           Cap
)
{
    LONG volatile *ctr = NULL;
    BOOLEAN        swallow = FALSE;

    if (InterlockedCompareExchange(&pDevContext->LogTxFailEpisodeCount, 0, 0) == 0)
    {
        if (InterlockedCompareExchange(&pDevContext->LogEpPending, 0, 0) != 0)
        {
            QcLogEpFlush(pDevContext);
        }
        return FALSE;
    }

    switch (Code)
    {
        case QCLOG_DIR_TX:
        {
            ULONG n = min(Cap, (ULONG)sizeof(pDevContext->LogEpData));
            if (!NT_SUCCESS(Status) && (pDevContext->LogEpLen != 0) && (Status == pDevContext->LogEpStatus) &&
                (A == pDevContext->LogEpLen) && (n == pDevContext->LogEpCap) &&
                ((n == 0) || (RtlCompareMemory(Data, pDevContext->LogEpData, n) == n)))
            {
                ctr = &pDevContext->LogEpTxFolded;
            }
            break;
        }
        case QCLOG_EV_WRITE_REQ:
            if ((Status == STATUS_PENDING) && (pDevContext->LogEpLen != 0) && (A == pDevContext->LogEpLen))
            {
                ctr = &pDevContext->LogEpWrFolded;
            }
            break;
        case QCLOG_EV_WT_THREAD:
            if (A == WRITE_THREAD_REQUEST_ARRIVE_EVENT)
            {
                ctr = &pDevContext->LogEpWtFolded;
            }
            break;
        case QCLOG_EV_RD_THREAD:
            if ((B == 0) && ((A == READ_THREAD_REQUEST_TIMEOUT_EVENT) || (A == READ_THREAD_REQUEST_ARRIVE_EVENT)))
            {
                swallow = TRUE;
            }
            break;
        case QCLOG_EV_READ_DONE:
            if ((Status == STATUS_TIMEOUT) && (A == 0) && (D == 0))
            {
                ctr = &pDevContext->LogEpRdFolded;
            }
            break;
        case QCLOG_EV_READ_QUEUED:
            if ((Status == STATUS_PENDING) && (C == 0) && (A == pDevContext->LogIdleLen) && (B == pDevContext->LogIdleCase))
            {
                swallow = TRUE;
            }
            break;
        default:
            break;
    }

    if ((ctr == NULL) && !swallow)
    {
        QcLogEpFlush(pDevContext);
        return FALSE;
    }
    if (ctr != NULL)
    {
        InterlockedIncrement(ctr);
    }
    {
        LONGLONG now = KeQueryPerformanceCounter(NULL).QuadPart;
        InterlockedCompareExchange64(&pDevContext->LogEpFoldStartQpc, now, 0);
        InterlockedExchange64(&pDevContext->LogEpFoldLastQpc, now);
    }
    InterlockedExchange(&pDevContext->LogEpPending, 1);
    return TRUE;
}

/****************************************************************************
 * QCLOG_RecordPacket - packet event + stats update. IRQL <= DISPATCH_LEVEL.
 ****************************************************************************/
_IRQL_requires_max_(DISPATCH_LEVEL)
VOID QCLOG_RecordPacket
(
    PDEVICE_CONTEXT pDevContext,
    UCHAR           Dir,
    NTSTATUS        Status,
    ULONG           UsbdStatus,
    ULONG           Length,
    const VOID     *Data
)
{
    QCLOG_PORT_STATS *s;
    PQCLOG_EVT        slot;
    ULONG             seq;
    ULONG             cap = 0;

    if (pDevContext == NULL)
    {
        return;
    }
    s = &pDevContext->LogStats;

    if (Status == STATUS_CANCELLED)
    {
        InterlockedIncrement(&s->Cancels);
    }
    else
    {
        switch (Dir)
        {
            case QCLOG_DIR_RX:
                if (NT_SUCCESS(Status))
                {
                    InterlockedIncrement64(&s->RxPkts);
                    InterlockedAdd64(&s->RxBytes, (LONG64)Length);
                }
                else
                {
                    InterlockedIncrement(&s->RxErrors);
                }
                break;
            case QCLOG_DIR_TX:
                if (NT_SUCCESS(Status))
                {
                    InterlockedIncrement64(&s->TxPkts);
                    InterlockedAdd64(&s->TxBytes, (LONG64)Length);
                }
                else
                {
                    InterlockedIncrement(&s->TxErrors);
                }
                break;
            case QCLOG_DIR_ZLP:
                InterlockedIncrement(&s->ZlpCount);
                if (!NT_SUCCESS(Status))
                {
                    InterlockedIncrement(&s->TxErrors);
                }
                break;
            case QCLOG_DIR_INT:
                if (!NT_SUCCESS(Status))
                {
                    InterlockedIncrement(&s->IntErrors);
                }
                break;
            default:
                break;
        }
    }

    if ((Data != NULL) && (Length > 0))
    {
        cap = min(Length, (ULONG)QCLOG_HIST_DATA);
    }
    if (QcLogEpFold(pDevContext, Dir, Status, Length, UsbdStatus, 0, 0, Data, cap))
    {
        return;  // identical failed retry during a write-failure episode
    }

    slot = QcLogSlotBegin(pDevContext, &seq);
    slot->Code = Dir;
    slot->Status = Status;
    slot->Req = 0;
    slot->A = Length;
    slot->B = UsbdStatus;
    if (cap > 0)
    {
        RtlCopyMemory(slot->u.Data, Data, cap);
    }
    slot->CapLen = (UCHAR)cap;
    QcLogSlotEnd(slot, seq);

    // template for folding identical failed retries
    if ((Dir == QCLOG_DIR_TX) && !NT_SUCCESS(Status))
    {
        ULONG n = min(cap, (ULONG)sizeof(pDevContext->LogEpData));
        if (n > 0)
        {
            RtlCopyMemory(pDevContext->LogEpData, Data, n);
        }
        pDevContext->LogEpCap = (UCHAR)n;
        pDevContext->LogEpStatus = Status;
        pDevContext->LogEpLen = Length;
    }

    // data from the device: everything sent so far counts as answered
    if ((Dir == QCLOG_DIR_RX) && NT_SUCCESS(Status) && (Length > 0))
    {
        InterlockedExchange64(&pDevContext->LogLastRxQpc, slot->Qpc);
        InterlockedExchange(&pDevContext->LogTxSinceRx, 0);
        InterlockedExchange64(&pDevContext->LogTxBytesSinceRx, 0);
        InterlockedExchange64(&pDevContext->LogFirstUnansweredTxQpc, 0);
    }
}

// Write failures are reported once per episode: TRUE only for the first failure since the last successful write.
static BOOLEAN QcLogTxFailBegin(PDEVICE_CONTEXT pDevContext, NTSTATUS Status, LONGLONG Now, PLONG Total)
{
    *Total = InterlockedIncrement(&pDevContext->LogTxFailCount);
    pDevContext->LogTxFailLastStatus = Status;
    if (InterlockedIncrement(&pDevContext->LogTxFailEpisodeCount) == 1)
    {
        pDevContext->LogTxFailStartQpc = Now;
        pDevContext->LogTxFailActive = TRUE;
        return TRUE;
    }
    return FALSE;
}

// A write completed OK: close the failure episode, if any, with one INFO line.
static VOID QcLogTxFailEnd(PDEVICE_CONTEXT pDevContext)
{
    LARGE_INTEGER freq;
    LONGLONG      now;
    LONG          n;

    if (InterlockedCompareExchange(&pDevContext->LogTxFailEpisodeCount, 0, 0) == 0)
    {
        return;  // fast path: no episode
    }
    QcLogEpFlush(pDevContext);  // folded retries land in the ring before the episode closes
    n = InterlockedExchange(&pDevContext->LogTxFailEpisodeCount, 0);
    if (n > 0)
    {
        now = KeQueryPerformanceCounter(&freq).QuadPart;
        pDevContext->LogTxFailActive = FALSE;
        QCLOG_INFO(pDevContext, QCSER_DBG_MASK_WRITE, "writes recovered after %ld failed writes over %lu ms (last failure status: 0x%x)",
                   n, QcLogMs(pDevContext->LogTxFailStartQpc, now, freq.QuadPart), pDevContext->LogTxFailLastStatus);
        pDevContext->LogTxFailStartQpc = 0;
    }
}

/****************************************************************************
 * QCLOG_NoteTxSendFail - write could not be handed to USB. IRQL <= DISPATCH_LEVEL.
 ****************************************************************************/
_IRQL_requires_max_(DISPATCH_LEVEL)
VOID QCLOG_NoteTxSendFail
(
    PDEVICE_CONTEXT pDevContext,
    WDFREQUEST      Request,
    PCSTR           Step,
    NTSTATUS        Status,
    ULONG           Length,
    BOOLEAN         RecordEvent
)
{
    LONG n;

    if (pDevContext == NULL)
    {
        return;
    }
    InterlockedIncrement(&pDevContext->LogStats.TxSendFail);
    if (RecordEvent)
    {
        QCLOG_RecordEvent(pDevContext, QCLOG_EV_WRITE_REQ, Request, Status, Length, 0,
                          (ULONG)pDevContext->WriteRequestPendingListLength, 0);
    }
    if (QcLogTxFailBegin(pDevContext, Status, KeQueryPerformanceCounter(NULL).QuadPart, &n))
    {
        QCLOG_ERROR(pDevContext, QCSER_DBG_MASK_WRITE, "write NOT SENT to USB (%s) status: 0x%x, len %lu, writes in flight %lu "
                    "(write failure #%ld this open; further failures summarised every 60 s until a write succeeds)",
                    Step, Status, Length, (ULONG)pDevContext->WriteRequestPendingListLength, n);
        QCLOG_DumpHistory(pDevContext, "tx send failure", FALSE);
    }
}

/****************************************************************************
 * QCLOG_NoteTxComplete - write URB completed. Tracks unanswered writes for
 * the "device not responding" check and reports timeouts/failures.
 * A cancelled write counts as a timeout when it was in flight at least as
 * long as its write timeout (WDF cancels timed-out sends); otherwise it was
 * cancelled by close/purge/power-down and is not reported.
 ****************************************************************************/
_IRQL_requires_max_(DISPATCH_LEVEL)
VOID QCLOG_NoteTxComplete
(
    PDEVICE_CONTEXT pDevContext,
    LONGLONG        SendQpc,
    ULONG           TimeoutMs,
    NTSTATUS        Status,
    ULONG           UsbdStatus,
    ULONG           Length
)
{
    LARGE_INTEGER freq;
    LONGLONG      now;
    ULONG         elapsed;
    LONG          n;

    if (pDevContext == NULL)
    {
        return;
    }
    now = KeQueryPerformanceCounter(&freq).QuadPart;

    if (NT_SUCCESS(Status))
    {
        QcLogTxFailEnd(pDevContext);
        if (Length > 0)
        {
            InterlockedIncrement(&pDevContext->LogTxSinceRx);
            InterlockedAdd64(&pDevContext->LogTxBytesSinceRx, (LONG64)Length);
            InterlockedCompareExchange64(&pDevContext->LogFirstUnansweredTxQpc, now, 0);
        }
        return;
    }

    elapsed = (SendQpc != 0) ? QcLogMs(SendQpc, now, freq.QuadPart) : 0;
    if ((Status == STATUS_IO_TIMEOUT) ||
        ((Status == STATUS_CANCELLED) && (SendQpc != 0) && (TimeoutMs > 0) &&
         (pDevContext->LogPortOpen != 0) && (elapsed + 20 >= TimeoutMs)))
    {
        InterlockedIncrement(&pDevContext->LogStats.TxTimeouts);
        if (QcLogTxFailBegin(pDevContext, Status, now, &n))
        {
            CHAR unread[80];
            LONG txs = pDevContext->LogTxSinceRx;

            unread[0] = 0;
            if (txs > 0)
            {
                RtlStringCbPrintfA(unread, sizeof(unread), "device has not read %ld earlier writes / %I64d B, ",
                                   txs, pDevContext->LogTxBytesSinceRx);
            }
            QCLOG_ERROR(pDevContext, QCSER_DBG_MASK_WRITE, "write TIMED OUT after %lu ms (timeout %lu ms), len %lu, status: 0x%x usbd: 0x%x, "
                        "%s(write failure #%ld this open; further failures summarised every 60 s until a write succeeds)",
                        elapsed, TimeoutMs, Length, Status, UsbdStatus, unread, n);
            QCLOG_DumpHistory(pDevContext, "tx timeout", FALSE);
        }
        return;
    }
    if (Status == STATUS_CANCELLED)
    {
        return;  // close / purge / power-down
    }

    if (QcLogTxFailBegin(pDevContext, Status, now, &n))
    {
        QCLOG_ERROR(pDevContext, QCSER_DBG_MASK_WRITE, "write URB FAILED status: 0x%x usbd: 0x%x, len %lu, after %lu ms "
                    "(write failure #%ld this open; further failures summarised every 60 s until a write succeeds)",
                    Status, UsbdStatus, Length, elapsed, n);
        QCLOG_DumpHistory(pDevContext, "tx urb error", FALSE);
    }
}

/****************************************************************************
 * QCLOG_RecordEvent - flow event. IRQL <= DISPATCH_LEVEL.
 ****************************************************************************/
static ULONG QcLogRecordEventSeq
(
    PDEVICE_CONTEXT pDevContext,
    USHORT          Code,
    WDFREQUEST      Request,
    NTSTATUS        Status,
    ULONG           A,
    ULONG           B,
    ULONG           C,
    ULONG           D
)
{
    PQCLOG_EVT slot;
    ULONG      seq;

    slot = QcLogSlotBegin(pDevContext, &seq);
    slot->Code = Code;
    slot->CapLen = 0;
    slot->Status = Status;
    slot->Req = (ULONG)(ULONG_PTR)Request;  // handle value only, never dereferenced
    slot->A = A;
    slot->B = B;
    slot->u.V[0] = C;
    slot->u.V[1] = D;
    slot->u.V[2] = 0;   // repeat count (polled IOCTLs)
    slot->u.V[3] = 0;   // ms from first to last repeat
    QcLogSlotEnd(slot, seq);
    return seq;
}

/****************************************************************************
 * QcLogIdleFold - folds idle read polling (read thread only). The cycle
 *   READ waiting -> RD-THREAD REQUEST_TIMEOUT -> READ timed out ->
 *   RD-THREAD REQUEST_ARRIVE -> READ waiting (same len/case/ms)
 * becomes a repeat count on the first READ waiting slot. Progress through an
 * unfinished cycle is kept in the slot's CapLen (unused by flow events) and
 * decoded with it, so no event is ever written late or out of order. Folding
 * stops if anything else was recorded after the slot or the slot was already
 * dumped. Returns TRUE if the event was consumed.
 ****************************************************************************/
static BOOLEAN QcLogIdleFold
(
    PDEVICE_CONTEXT pDevContext,
    USHORT          Code,
    WDFREQUEST      Request,
    NTSTATUS        Status,
    ULONG           A,
    ULONG           B,
    ULONG           C,
    ULONG           D
)
{
    ULONG      cur, s, done;
    UCHAR      phase;
    PQCLOG_EVT slot;

    if (((Code != QCLOG_EV_RD_THREAD) && (Code != QCLOG_EV_READ_QUEUED) && (Code != QCLOG_EV_READ_DONE)) ||
        !pDevContext->LogIdleActive)
    {
        return FALSE;  // other threads never touch the fold state
    }

    s = pDevContext->LogIdleSeq;
    phase = pDevContext->LogIdlePhase;
    slot = &pDevContext->LogHist[s & (QCLOG_HIST_DEPTH - 1)];
    cur = (ULONG)InterlockedCompareExchange(&pDevContext->LogHistIdx, 0, 0);
    done = (ULONG)InterlockedCompareExchange(&pDevContext->LogDumpedSeq, 0, 0);

    if ((cur == s + 1) && ((LONG)(s - done) >= 0) && (slot->Seq == s + 1) && (slot->Code == QCLOG_EV_READ_QUEUED))
    {
        switch (phase)
        {
            case 0:
                if ((Code == QCLOG_EV_RD_THREAD) && (A == READ_THREAD_REQUEST_TIMEOUT_EVENT) && (B == 0))
                {
                    pDevContext->LogIdlePhase = 1;
                    slot->CapLen = 1;
                    return TRUE;
                }
                break;
            case 1:
                if ((Code == QCLOG_EV_READ_DONE) && (Request == NULL) && (Status == STATUS_TIMEOUT) && (D == 0))
                {
                    pDevContext->LogIdlePhase = 2;
                    slot->CapLen = 2;
                    return TRUE;
                }
                break;
            case 2:
                if ((Code == QCLOG_EV_RD_THREAD) && (A == READ_THREAD_REQUEST_ARRIVE_EVENT) && (B == 0))
                {
                    pDevContext->LogIdlePhase = 3;
                    slot->CapLen = 3;
                    return TRUE;
                }
                break;
            default:
                if ((Code == QCLOG_EV_READ_QUEUED) && (A == pDevContext->LogIdleLen) && (B == pDevContext->LogIdleCase) &&
                    (C == 0) && (D == slot->u.V[1]))
                {
                    LARGE_INTEGER freq;
                    LONGLONG      now = KeQueryPerformanceCounter(&freq).QuadPart;
                    slot->u.V[2]++;     // completed timeout cycles
                    slot->u.V[3] = QcLogMs(slot->Qpc, now, freq.QuadPart);
                    pDevContext->LogIdlePhase = 0;
                    slot->CapLen = 0;
                    return TRUE;
                }
                break;
        }
    }

    // fold broken: the partial cycle is already in the slot's CapLen; this event is recorded normally
    UNREFERENCED_PARAMETER(phase);
    pDevContext->LogIdleActive = FALSE;
    pDevContext->LogIdlePhase = 0;
    return FALSE;
}

_IRQL_requires_max_(DISPATCH_LEVEL)
VOID QCLOG_RecordEvent
(
    PDEVICE_CONTEXT pDevContext,
    USHORT          Code,
    WDFREQUEST      Request,
    NTSTATUS        Status,
    ULONG           A,
    ULONG           B,
    ULONG           C,
    ULONG           D
)
{
    ULONG cur, last;

    if (pDevContext == NULL)
    {
        return;
    }

    // fold retry traffic during a write-failure episode (any thread)
    if (QcLogEpFold(pDevContext, Code, Status, A, B, C, D, NULL, 0))
    {
        return;
    }

    // fold idle read polling (repeated timeout + re-queue); read thread only
    if (QcLogIdleFold(pDevContext, Code, Request, Status, A, B, C, D))
    {
        return;
    }

    // fold consecutive ring-served reads of the same length (byte-at-a-time apps); read thread only
    cur = (ULONG)InterlockedCompareExchange(&pDevContext->LogHistIdx, 0, 0);
    last = pDevContext->LogLastReadSeq;
    if ((cur != 0) && (last == cur - 1))
    {
        PQCLOG_EVT slot = &pDevContext->LogHist[last & (QCLOG_HIST_DEPTH - 1)];
        if ((slot->Seq == last + 1) && (slot->Code == QCLOG_EV_READ_DONE))
        {
            if ((Code == QCLOG_EV_RD_THREAD) && (A == READ_THREAD_REQUEST_ARRIVE_EVENT))
            {
                return;  // wake-up between folded reads carries no extra information
            }
            if ((Code == QCLOG_EV_READ_DONE) && (C == QCLOG_RD_PATH_RING) && NT_SUCCESS(Status) &&
                (B == pDevContext->LogLastReadLen))
            {
                LARGE_INTEGER freq;
                LONGLONG      now = KeQueryPerformanceCounter(&freq).QuadPart;
                slot->A += A;            // total bytes copied
                slot->u.V[1] = D;        // ring left after the latest read
                slot->u.V[2]++;          // extra reads folded in
                if (freq.QuadPart > 0)
                {
                    slot->u.V[3] = (ULONG)(((now - slot->Qpc) * 1000) / freq.QuadPart);
                }
                return;
            }
        }
    }

    last = QcLogRecordEventSeq(pDevContext, Code, Request, Status, A, B, C, D);
    if ((Code == QCLOG_EV_READ_DONE) && (C == QCLOG_RD_PATH_RING) && NT_SUCCESS(Status))
    {
        pDevContext->LogLastReadSeq = last;
        pDevContext->LogLastReadLen = B;
    }
    if ((Code == QCLOG_EV_READ_QUEUED) && (C == 0))
    {
        // total/constant timeout wait: candidate for the idle fold
        pDevContext->LogIdleSeq = last;
        pDevContext->LogIdleLen = A;
        pDevContext->LogIdleCase = B;
        pDevContext->LogIdlePhase = 0;
        pDevContext->LogIdleActive = TRUE;
    }
}

/****************************************************************************
 * QCLOG_RecordPoll - GET-type IOCTL. If it is identical (code, status, values)
 * to the poll recorded immediately before it, with nothing else recorded in
 * between, it is folded into that slot as a repeat count instead of using a
 * new slot. Called from the sequential IOCTL queue only.
 ****************************************************************************/
_IRQL_requires_max_(DISPATCH_LEVEL)
VOID QCLOG_RecordPoll
(
    PDEVICE_CONTEXT pDevContext,
    ULONG           Code,
    WDFREQUEST      Request,
    NTSTATUS        Status,
    ULONG           Info,
    ULONG           V1,
    ULONG           V2
)
{
    ULONG key, cur, last;

    if (pDevContext == NULL)
    {
        return;
    }
    key = (Code * 2654435761u) ^ (ULONG)Status ^ (V1 * 40503u) ^ (V2 << 13) ^ (Info << 24);
    cur = (ULONG)InterlockedCompareExchange(&pDevContext->LogHistIdx, 0, 0);
    last = pDevContext->LogLastPollSeq;
    if ((cur != 0) && (last == cur - 1) && (key == pDevContext->LogLastPollKey))
    {
        PQCLOG_EVT slot = &pDevContext->LogHist[last & (QCLOG_HIST_DEPTH - 1)];
        if ((slot->Seq == last + 1) && (slot->Code == QCLOG_EV_IOCTL) && (slot->A == Code))
        {
            LARGE_INTEGER freq;
            LONGLONG      now = KeQueryPerformanceCounter(&freq).QuadPart;
            slot->u.V[2]++;
            if (freq.QuadPart > 0)
            {
                slot->u.V[3] = (ULONG)(((now - slot->Qpc) * 1000) / freq.QuadPart);
            }
            return;
        }
    }
    pDevContext->LogLastPollSeq = QcLogRecordEventSeq(pDevContext, QCLOG_EV_IOCTL, Request, Status, Code, Info, V1, V2);
    pDevContext->LogLastPollKey = key;
}

/****************************************************************************
 * Stats
 ****************************************************************************/
static LONG64 QcLogStatsSig(PDEVICE_CONTEXT pDevContext)
{
    QCLOG_PORT_STATS *s = &pDevContext->LogStats;
    return s->RxPkts + s->TxPkts + s->RxErrors + s->TxErrors + s->IntErrors + s->Cancels +
           s->RingOverflows + s->SerialStateCount + s->D0Entries + s->D0Exits +
           s->TxSendFail + s->TxTimeouts + s->NoRespEvents;
}

_IRQL_requires_max_(DISPATCH_LEVEL)
VOID QCLOG_StatsLine(PDEVICE_CONTEXT pDevContext, PCSTR Reason)
{
    QCLOG_PORT_STATS *s;

    if (pDevContext == NULL)
    {
        return;
    }
    s = &pDevContext->LogStats;
    pDevContext->LogLastStatsSig = QcLogStatsSig(pDevContext);

    QCLOG_INFO
    (
        pDevContext, QCSER_DBG_MASK_CONTROL,
        "stats[%s] rx=%I64dB/%I64dp tx=%I64dB/%I64dp err(rx/tx/int)=%ld/%ld/%ld cancel=%ld zlp=%ld "
        "ring_hw=%lu ovf=%ld backlog_pk(rx/tx)=%lu/%lu open/close=%ld/%ld d0(in/out)=%ld/%ld serstate=%ld dump_supp=%ld "
        "tx_sendfail=%ld tx_timeout=%ld noresp=%ld",
        Reason, s->RxBytes, s->RxPkts, s->TxBytes, s->TxPkts,
        s->RxErrors, s->TxErrors, s->IntErrors, s->Cancels, s->ZlpCount,
        s->RingHighWater, s->RingOverflows, s->RxPendingPeak, s->TxPendingPeak,
        s->Opens, s->Closes, s->D0Entries, s->D0Exits, s->SerialStateCount,
        pDevContext->LogDumpSuppressed, s->TxSendFail, s->TxTimeouts, s->NoRespEvents
    );
}

/****************************************************************************
 * QcLogWatch - stall checks, once per QCLOG_WATCH_PERIOD_MS while open.
 * Only reads driver state; each condition is reported once when it starts
 * (ERROR + forced flow dump) and once when it clears (INFO).
 ****************************************************************************/
static VOID QcLogWatch(PDEVICE_CONTEXT pDevContext, LONGLONG Now, LONGLONG Freq)
{
    LONG   txs   = pDevContext->LogTxSinceRx;
    LONG64 first = pDevContext->LogFirstUnansweredTxQpc;
    LONG64 since = pDevContext->LogTxPendSinceQpc;
    ULONG  txPend = (ULONG)pDevContext->WriteRequestPendingListLength;
    ULONG  rxPend = (ULONG)pDevContext->UrbReadPendingListLength;

    // 1. writes reached the device but nothing came back; only time in D0 counts
    //    (a suspend started by the driver is not the device ignoring data)
    if (!pDevContext->LogNoRespActive)
    {
        if ((first != 0) && (pDevContext->LogInD0 == 0))
        {
            InterlockedCompareExchange64(&pDevContext->LogFirstUnansweredTxQpc, Now, first);
        }
        else if ((txs > 0) && (first != 0) && (QcLogMs(first, Now, Freq) >= QCLOG_STALL_MS))
        {
            LONG64 lastRx = pDevContext->LogLastRxQpc;
            CHAR   rxDesc[48];
            pDevContext->LogNoRespActive = TRUE;
            pDevContext->LogNoRespStartQpc = first;
            InterlockedIncrement(&pDevContext->LogStats.NoRespEvents);
            if (lastRx != 0)
            {
                RtlStringCbPrintfA(rxDesc, sizeof(rxDesc), "last RX %lu ms ago", QcLogMs(lastRx, Now, Freq));
            }
            else
            {
                RtlStringCbPrintfA(rxDesc, sizeof(rxDesc), "no RX since open");
            }
            QCLOG_ERROR(pDevContext, QCSER_DBG_MASK_READ,
                        "device NOT RESPONDING: %ld writes / %I64d B sent OK, no RX data for %lu ms after them "
                        "(%s), rx urbs pending %lu, writes in flight %lu",
                        txs, pDevContext->LogTxBytesSinceRx, QcLogMs(first, Now, Freq), rxDesc, rxPend, txPend);
            QCLOG_DumpHistory(pDevContext, "device not responding", TRUE);
        }
    }
    else if (txs == 0)
    {
        pDevContext->LogNoRespActive = FALSE;
        QCLOG_INFO(pDevContext, QCSER_DBG_MASK_READ, "device responding again (no-response period %lu ms)",
                   QcLogMs(pDevContext->LogNoRespStartQpc, Now, Freq));
    }

    // 2. writes in flight but none completing
    if (!pDevContext->LogTxStuckActive)
    {
        if ((txPend > 0) && (since != 0) && (QcLogMs(since, Now, Freq) >= QCLOG_STALL_MS))
        {
            pDevContext->LogTxStuckActive = TRUE;
            QCLOG_ERROR(pDevContext, QCSER_DBG_MASK_WRITE,
                        "write STUCK: no write completed for %lu ms while %lu writes in flight (%I64u B), timeouts WM=%lu WC=%lu",
                        QcLogMs(since, Now, Freq), txPend, (ULONG64)pDevContext->WriteRequestPendingListDataSize,
                        pDevContext->Timeouts.WriteTotalTimeoutMultiplier, pDevContext->Timeouts.WriteTotalTimeoutConstant);
            QCLOG_DumpHistory(pDevContext, "write stuck", TRUE);
        }
    }
    else if ((txPend == 0) || (since == 0) || (QcLogMs(since, Now, Freq) < QCLOG_STALL_MS))
    {
        pDevContext->LogTxStuckActive = FALSE;
        QCLOG_INFO(pDevContext, QCSER_DBG_MASK_WRITE, "writes completing again (%lu in flight)", txPend);
    }

    // 3. no read URB at the device: incoming data cannot be received
    if ((pDevContext->UrbReadListCapacity > 0) && (pDevContext->LogInD0 != 0))
    {
        if (rxPend == 0)
        {
            if (pDevContext->LogNoRxUrbSinceQpc == 0)
            {
                pDevContext->LogNoRxUrbSinceQpc = Now;
            }
            else if (!pDevContext->LogNoRxUrbActive && (QcLogMs(pDevContext->LogNoRxUrbSinceQpc, Now, Freq) >= QCLOG_STALL_MS))
            {
                pDevContext->LogNoRxUrbActive = TRUE;
                QCLOG_ERROR(pDevContext, QCSER_DBG_MASK_READ,
                            "NO READ URB outstanding for %lu ms - device data cannot be received (completed %lu, free %lu, ring %lu B used)",
                            QcLogMs(pDevContext->LogNoRxUrbSinceQpc, Now, Freq),
                            (ULONG)pDevContext->UrbReadCompletionListLength, (ULONG)pDevContext->UrbReadFreeListLength,
                            pDevContext->AmountInInQueue);
                QCLOG_DumpHistory(pDevContext, "no read urb", TRUE);
            }
        }
        else
        {
            pDevContext->LogNoRxUrbSinceQpc = 0;
            if (pDevContext->LogNoRxUrbActive)
            {
                pDevContext->LogNoRxUrbActive = FALSE;
                QCLOG_INFO(pDevContext, QCSER_DBG_MASK_READ, "read URBs outstanding again (%lu)", rxPend);
            }
        }
    }
    else
    {
        pDevContext->LogNoRxUrbSinceQpc = 0;  // suspended or no URB pipeline (LPC/VI)
    }

    // 3b. RX data waiting in the ring for >= 5 s in D0: the application is not reading
    if ((pDevContext->LogInD0 != 0) && (pDevContext->AmountInInQueue > 0))
    {
        if (pDevContext->LogRxWaitSinceQpc == 0)
        {
            pDevContext->LogRxWaitSinceQpc = Now;
        }
        else if (!pDevContext->LogRxWaitActive && (QcLogMs(pDevContext->LogRxWaitSinceQpc, Now, Freq) >= QCLOG_STALL_MS))
        {
            pDevContext->LogRxWaitActive = TRUE;
            QCLOG_ERROR(pDevContext, QCSER_DBG_MASK_READ,
                        "RX data waiting, no read from app for %lu ms (%lu B in ring, rx urbs pending %lu)",
                        QcLogMs(pDevContext->LogRxWaitSinceQpc, Now, Freq), pDevContext->AmountInInQueue, rxPend);
            QCLOG_DumpHistory(pDevContext, "app not reading", FALSE);
        }
    }
    else
    {
        if (pDevContext->LogRxWaitActive)
        {
            pDevContext->LogRxWaitActive = FALSE;
            QCLOG_INFO(pDevContext, QCSER_DBG_MASK_READ, "RX data no longer waiting (waited %lu ms)",
                       QcLogMs(pDevContext->LogRxWaitSinceQpc, Now, Freq));
        }
        pDevContext->LogRxWaitSinceQpc = 0;
    }

    // 4. write failure episode still going: one summary line per minute, no dump
    {
        LONG     n = InterlockedCompareExchange(&pDevContext->LogTxFailEpisodeCount, 0, 0);
        LONGLONG start = pDevContext->LogTxFailStartQpc;
        if ((n > 0) && (start != 0) && (QcLogMs(start, Now, Freq) >= QCLOG_STATS_PERIOD_MS) &&
            ((pDevContext->LogTick % (QCLOG_STATS_PERIOD_MS / QCLOG_WATCH_PERIOD_MS)) == 0))
        {
            QCLOG_ERROR(pDevContext, QCSER_DBG_MASK_WRITE,
                        "write failures continuing: %ld failed writes since first failure %lu ms ago, last status: 0x%x, writes in flight %lu",
                        n, QcLogMs(start, Now, Freq), pDevContext->LogTxFailLastStatus, txPend);
        }
    }
}

// Watch timer while the port is open: stall checks every tick, stats line every 60 s if changed.
VOID QcLogStatsTimer(WDFTIMER Timer)
{
    PDEVICE_CONTEXT pDevContext = QCDevGetContext((WDFDEVICE)WdfTimerGetParentObject(Timer));
    LARGE_INTEGER   freq;
    LONGLONG        now = KeQueryPerformanceCounter(&freq).QuadPart;

    if (InterlockedCompareExchange(&pDevContext->LogPortOpen, 0, 0) == 0)
    {
        return;
    }
    pDevContext->LogTick++;
    if (((pDevContext->LogTick % (QCLOG_STATS_PERIOD_MS / QCLOG_WATCH_PERIOD_MS)) == 0) &&
        (QcLogStatsSig(pDevContext) != pDevContext->LogLastStatsSig))
    {
        QCLOG_StatsLine(pDevContext, "periodic");
    }
    QcLogWatch(pDevContext, now, freq.QuadPart);
}

/****************************************************************************
 * QcLogDump - snapshot the events recorded since the previous dump and queue
 * them for decoding. IRQL <= DISPATCH_LEVEL.
 ****************************************************************************/
static VOID QcLogDump(PDEVICE_CONTEXT pDevContext, PCSTR Reason, BOOLEAN Force, BOOLEAN EmitStats, BOOLEAN SkipIfEmpty)
{
    LARGE_INTEGER    now, freq, sysTime;
    LONG64           last;
    LONG             suppressed;
    PQCLOG_HIST_SNAP snap;
    PQCLOG_ENTRY     entry;
    ULONG            end, done, start, avail, lost, s, n = 0, torn = 0;

    if ((pDevContext == NULL) || (InterlockedCompareExchange(&gQcLog.Initialized, 0, 0) == 0))
    {
        return;
    }

    QcLogEpFlush(pDevContext);  // folded episode counts belong in this dump
    end = (ULONG)InterlockedCompareExchange(&pDevContext->LogHistIdx, 0, 0);
    done = (ULONG)InterlockedCompareExchange(&pDevContext->LogDumpedSeq, 0, 0);
    if (end == done)
    {
        // nothing new since the previous dump: no empty REPLAY block, stats only if explicitly forced
        if (!SkipIfEmpty && Force && EmitStats)
        {
            QCLOG_StatsLine(pDevContext, Reason);
        }
        return;
    }

    // per-port rate limit; a failure storm produces one dump per window
    now = KeQueryPerformanceCounter(&freq);
    last = InterlockedCompareExchange64(&pDevContext->LogLastDumpQpc, 0, 0);
    if (!Force && (last != 0) && ((now.QuadPart - last) < (freq.QuadPart * QCLOG_DUMP_MIN_GAP_MS) / 1000))
    {
        InterlockedIncrement(&pDevContext->LogDumpSuppressed);
        return;
    }
    if ((InterlockedCompareExchange64(&pDevContext->LogLastDumpQpc, now.QuadPart, last) != last) && !Force)
    {
        InterlockedIncrement(&pDevContext->LogDumpSuppressed);  // lost race to a concurrent dump
        return;
    }

    if (!ExAcquireRundownProtection(&gQcLog.Rundown))
    {
        return;
    }

    suppressed = InterlockedExchange(&pDevContext->LogDumpSuppressed, 0);
    if (EmitStats)
    {
        QCLOG_StatsLine(pDevContext, Reason);
    }

    avail = end - done;
    lost = (avail > QCLOG_HIST_DEPTH) ? (avail - QCLOG_HIST_DEPTH) : 0;
    start = end - (avail - lost);
    InterlockedExchange(&pDevContext->LogDumpedSeq, (LONG)end);

    snap = (PQCLOG_HIST_SNAP)ExAllocatePoolZero(NonPagedPoolNx, sizeof(QCLOG_HIST_SNAP), QCLOG_TAG);
    if (snap == NULL)
    {
        InterlockedIncrement(&gQcLog.Dropped);
        goto exit;
    }

    for (s = start; s != end; s++)
    {
        volatile QCLOG_EVT *src = &pDevContext->LogHist[s & (QCLOG_HIST_DEPTH - 1)];
        ULONG seq1, seq2;

        seq1 = src->Seq;
        KeMemoryBarrier();
        RtlCopyMemory(&snap->Evt[n], (const VOID *)src, sizeof(QCLOG_EVT));
        KeMemoryBarrier();
        seq2 = src->Seq;

        if ((seq1 == s + 1) && (seq2 == s + 1))
        {
            snap->Evt[n].Seq = s;
            n++;
        }
        else
        {
            torn++;  // overwritten or still being written
        }
    }
    snap->Count = n;
    snap->SnapQpc = now.QuadPart;
    snap->Freq = freq.QuadPart;
    KeQuerySystemTimePrecise(&sysTime);
    ExSystemTimeToLocalTime(&sysTime, &snap->SnapLocalTime);
    QcLogPortName(pDevContext, snap->Port, sizeof(snap->Port));

    entry = QcLogFormat
    (
        pDevContext, QCSER_DBG_MASK_CONTROL, QCSER_DBG_LEVEL_INFO, __FUNCTION__, __LINE__,
        "=== flow history REPLAY (%s): %lu events (seq %lu..%lu), %lu overwritten before dump, %lu torn, %ld dumps suppressed; "
        "event times below are when each event happened ===",
        Reason, n, start, (end > 0) ? (end - 1) : 0, lost, torn, suppressed
    );
    if (entry == NULL)
    {
        ExFreePoolWithTag(snap, QCLOG_TAG);
        goto exit;
    }
    entry->Hist = snap;
    QcLogEnqueue(entry);

exit:
    ExReleaseRundownProtection(&gQcLog.Rundown);
}

_IRQL_requires_max_(DISPATCH_LEVEL)
VOID QCLOG_DumpHistory(PDEVICE_CONTEXT pDevContext, PCSTR Reason, BOOLEAN Force)
{
    QcLogDump(pDevContext, Reason, Force, TRUE, FALSE);
}

/****************************************************************************
 * Port lifecycle hooks (PASSIVE_LEVEL)
 ****************************************************************************/
_IRQL_requires_(PASSIVE_LEVEL)
NTSTATUS QCLOG_PortInit(PDEVICE_CONTEXT pDevContext)
{
    WDF_TIMER_CONFIG      timerConfig;
    WDF_OBJECT_ATTRIBUTES attributes;
    NTSTATUS              status;

    WDF_TIMER_CONFIG_INIT_PERIODIC(&timerConfig, QcLogStatsTimer, QCLOG_WATCH_PERIOD_MS);
    timerConfig.AutomaticSerialization = FALSE;
    WDF_OBJECT_ATTRIBUTES_INIT(&attributes);
    attributes.ParentObject = pDevContext->Device;

    status = WdfTimerCreate(&timerConfig, &attributes, &pDevContext->LogStatsTimer);
    if (!NT_SUCCESS(status))
    {
        pDevContext->LogStatsTimer = NULL;
        QCLOG_ERROR(pDevContext, QCSER_DBG_MASK_CONTROL, "stats timer create FAILED status: 0x%x (periodic stats disabled)", status);
    }
    return status;
}

// Report back-to-back control-op repeats that were collapsed (IOCTL dispatch is sequential).
VOID QCLOG_FlushControlRepeat(PDEVICE_CONTEXT pDevContext)
{
    LONG n = InterlockedExchange(&pDevContext->LogCtlRepeat, 0);
    if (n > 0)
    {
        QCLOG_INFO(pDevContext, QCSER_DBG_MASK_CONTROL, "(previous control line repeated %ld more times)", n);
    }
}

_IRQL_requires_(PASSIVE_LEVEL)
VOID QCLOG_PortOpen(PDEVICE_CONTEXT pDevContext)
{
    LONG  opens = InterlockedIncrement(&pDevContext->LogStats.Opens);
    ULONG pid = (ULONG)(ULONG_PTR)PsGetCurrentProcessId();

    QCLOG_RecordEvent(pDevContext, QCLOG_EV_CREATE, NULL, STATUS_SUCCESS, pid, (ULONG)opens, 0, 0);
    InterlockedExchange(&pDevContext->LogIoctlFailCount, 0);
    InterlockedExchange(&pDevContext->LogCtlRepeat, 0);
    pDevContext->LogLastCtlSig = 0;
    // peaks are per-open; the preceding "close" stats line already recorded the last session's values
    InterlockedExchange((LONG volatile *)&pDevContext->LogStats.RingHighWater, 0);
    InterlockedExchange((LONG volatile *)&pDevContext->LogStats.RxPendingPeak, 0);
    InterlockedExchange((LONG volatile *)&pDevContext->LogStats.TxPendingPeak, 0);
    // stall-detection state is per open
    InterlockedExchange64(&pDevContext->LogLastRxQpc, 0);
    InterlockedExchange64(&pDevContext->LogFirstUnansweredTxQpc, 0);
    InterlockedExchange64(&pDevContext->LogTxBytesSinceRx, 0);
    InterlockedExchange(&pDevContext->LogTxSinceRx, 0);
    InterlockedExchange(&pDevContext->LogTxFailCount, 0);
    InterlockedExchange(&pDevContext->LogTxFailEpisodeCount, 0);
    pDevContext->LogTxFailActive = FALSE;
    pDevContext->LogTxFailStartQpc = 0;
    pDevContext->LogTxFailLastStatus = STATUS_SUCCESS;
    pDevContext->LogIdleActive = FALSE;
    pDevContext->LogIdlePhase = 0;
    InterlockedExchange(&pDevContext->LogEpPending, 0);
    InterlockedExchange(&pDevContext->LogEpTxFolded, 0);
    InterlockedExchange(&pDevContext->LogEpWrFolded, 0);
    InterlockedExchange(&pDevContext->LogEpRdFolded, 0);
    InterlockedExchange(&pDevContext->LogEpWtFolded, 0);
    InterlockedExchange64(&pDevContext->LogEpFoldStartQpc, 0);
    InterlockedExchange64(&pDevContext->LogEpFoldLastQpc, 0);
    pDevContext->LogEpLen = 0;
    pDevContext->LogEpCap = 0;
    pDevContext->LogRxWaitSinceQpc = 0;
    pDevContext->LogRxWaitActive = FALSE;
    pDevContext->LogNoRespActive = FALSE;
    pDevContext->LogTxStuckActive = FALSE;
    pDevContext->LogNoRxUrbActive = FALSE;
    pDevContext->LogNoRxUrbSinceQpc = 0;
    pDevContext->LogTick = 0;
    InterlockedExchange(&pDevContext->LogPortOpen, 1);
    QCLOG_INFO(pDevContext, QCSER_DBG_MASK_CIRP, "port opened (open #%ld) by pid 0x%x", opens, pid);
    QCLOG_StatsLine(pDevContext, "open");

    if (pDevContext->LogStatsTimer != NULL)
    {
        WdfTimerStart(pDevContext->LogStatsTimer, WDF_REL_TIMEOUT_IN_MS(QCLOG_WATCH_PERIOD_MS));
    }
}

_IRQL_requires_(PASSIVE_LEVEL)
VOID QCLOG_PortClose(PDEVICE_CONTEXT pDevContext)
{
    LONG  closes;
    ULONG pid = (ULONG)(ULONG_PTR)PsGetCurrentProcessId();

    if (pDevContext->LogStatsTimer != NULL)
    {
        WdfTimerStop(pDevContext->LogStatsTimer, TRUE);
    }
    InterlockedExchange(&pDevContext->LogPortOpen, 0);
    closes = InterlockedIncrement(&pDevContext->LogStats.Closes);
    QCLOG_RecordEvent(pDevContext, QCLOG_EV_CLOSE, NULL, STATUS_SUCCESS, pid, (ULONG)closes, 0, 0);
    QCLOG_FlushControlRepeat(pDevContext);
    pDevContext->LogLastCtlSig = 0;
    {
        LONG n = InterlockedCompareExchange(&pDevContext->LogTxFailEpisodeCount, 0, 0);
        if (n > 0)
        {
            LARGE_INTEGER freq;
            LONGLONG      now = KeQueryPerformanceCounter(&freq).QuadPart;
            QCLOG_ERROR(pDevContext, QCSER_DBG_MASK_WRITE, "port closing with write failures unresolved: %ld failed writes over %lu ms, last status: 0x%x",
                        n, QcLogMs(pDevContext->LogTxFailStartQpc, now, freq.QuadPart), pDevContext->LogTxFailLastStatus);
        }
    }
    QCLOG_StatsLine(pDevContext, "close");
    QCLOG_INFO(pDevContext, QCSER_DBG_MASK_CIRP, "port closed (close #%ld) by pid 0x%x", closes, pid);

    // every session's flow is kept: forced, but only events since the last dump are written
    QcLogDump(pDevContext, "close", TRUE, FALSE, TRUE);
}

/****************************************************************************
 * Worker-side file helpers (PASSIVE_LEVEL, worker thread only)
 ****************************************************************************/
static NTSTATUS QcLogOpenDir(VOID)
{
    static UCHAR              sidSystem[] = { 1, 1, 0, 0, 0, 0, 0, 5, 18, 0, 0, 0 };                    // S-1-5-18
    static UCHAR              sidAdmins[] = { 1, 2, 0, 0, 0, 0, 0, 5, 32, 0, 0, 0, 0x20, 2, 0, 0 };     // S-1-5-32-544
    UNICODE_STRING            path = RTL_CONSTANT_STRING(QCLOG_DIR_PATH);
    OBJECT_ATTRIBUTES         oa;
    IO_STATUS_BLOCK           iosb;
    FILE_BASIC_INFORMATION    basic;
    NTSTATUS                  status;
    QCLOG_SD                  sd;
    ULONG                     acl[32];   // ULONG-aligned ACL buffer (128 bytes)
    PSECURITY_DESCRIPTOR      psd = NULL;

    // explicit, protected DACL; only applied if the directory is created now
    if (NT_SUCCESS(RtlCreateSecurityDescriptor(&sd, SECURITY_DESCRIPTOR_REVISION)) &&
        NT_SUCCESS(RtlCreateAcl((PACL)acl, sizeof(acl), QCLOG_ACL_REVISION)) &&
        NT_SUCCESS(RtlAddAccessAllowedAceEx((PACL)acl, QCLOG_ACL_REVISION, QCLOG_ACE_INHERIT, FILE_ALL_ACCESS, (PSID)sidSystem)) &&
        NT_SUCCESS(RtlAddAccessAllowedAceEx((PACL)acl, QCLOG_ACL_REVISION, QCLOG_ACE_INHERIT, FILE_ALL_ACCESS, (PSID)sidAdmins)) &&
        NT_SUCCESS(RtlSetDaclSecurityDescriptor(&sd, TRUE, (PACL)acl, FALSE)))
    {
        sd.Control |= SE_DACL_PROTECTED;
        psd = &sd;
    }

    InitializeObjectAttributes(&oa, &path, OBJ_KERNEL_HANDLE | OBJ_CASE_INSENSITIVE, NULL, psd);
    status = ZwCreateFile
    (
        &gQcLog.Dir,
        FILE_LIST_DIRECTORY | FILE_TRAVERSE | FILE_READ_ATTRIBUTES | SYNCHRONIZE,
        &oa, &iosb, NULL, FILE_ATTRIBUTE_DIRECTORY,
        FILE_SHARE_READ | FILE_SHARE_WRITE, FILE_OPEN_IF,
        FILE_DIRECTORY_FILE | FILE_SYNCHRONOUS_IO_NONALERT | FILE_OPEN_REPARSE_POINT,
        NULL, 0
    );
    if (!NT_SUCCESS(status))
    {
        gQcLog.Dir = NULL;
        return status;  // volume not ready yet - retried later
    }

    // refuse a redirected (junction/symlink) log directory
    status = ZwQueryInformationFile(gQcLog.Dir, &iosb, &basic, sizeof(basic), FileBasicInformation);
    if (!NT_SUCCESS(status) || (basic.FileAttributes & FILE_ATTRIBUTE_REPARSE_POINT))
    {
        ZwClose(gQcLog.Dir);
        gQcLog.Dir = NULL;
        gQcLog.Disabled = TRUE;
        return STATUS_ACCESS_DENIED;
    }
    return STATUS_SUCCESS;
}

// Highest existing file index in the log directory (0 if none).
static ULONG QcLogFindLastIndex(VOID)
{
    UNICODE_STRING  mask = RTL_CONSTANT_STRING(QCLOG_FILE_MASK);
    IO_STATUS_BLOCK iosb;
    PUCHAR          buf;
    ULONG           maxIndex = 0;
    BOOLEAN         restart = TRUE;
    const ULONG     prefixChars = (ULONG)(sizeof(QCLOG_FILE_PREFIX) / sizeof(WCHAR)) - 1;

    buf = (PUCHAR)ExAllocatePoolZero(PagedPool, PAGE_SIZE, QCLOG_TAG);
    if (buf == NULL)
    {
        return 0;
    }

    while (NT_SUCCESS(ZwQueryDirectoryFile(gQcLog.Dir, NULL, NULL, NULL, &iosb, buf, PAGE_SIZE,
                                           FileNamesInformation, FALSE, &mask, restart)))
    {
        PFILE_NAMES_INFORMATION info = (PFILE_NAMES_INFORMATION)buf;

        restart = FALSE;
        for (;;)
        {
            ULONG chars = info->FileNameLength / sizeof(WCHAR);
            ULONG idx = 0, i;

            for (i = prefixChars; (i < chars) && (info->FileName[i] >= L'0') && (info->FileName[i] <= L'9'); i++)
            {
                idx = (idx * 10) + (ULONG)(info->FileName[i] - L'0');
            }
            if (idx > maxIndex)
            {
                maxIndex = idx;
            }
            if (info->NextEntryOffset == 0)
            {
                break;
            }
            info = (PFILE_NAMES_INFORMATION)((PUCHAR)info + info->NextEntryOffset);
        }
    }

    ExFreePoolWithTag(buf, QCLOG_TAG);
    return maxIndex;
}

static NTSTATUS QcLogMakeName(ULONG Index, PWCHAR Buffer, size_t Size, PUNICODE_STRING Name)
{
    NTSTATUS status = RtlStringCbPrintfW(Buffer, Size, QCLOG_FILE_PREFIX L"%06lu.log", Index);
    RtlInitUnicodeString(Name, Buffer);
    return status;
}

static NTSTATUS QcLogOpenFile(VOID)
{
    WCHAR                     nameBuf[64];
    UNICODE_STRING            name;
    OBJECT_ATTRIBUTES         oa;
    IO_STATUS_BLOCK           iosb;
    FILE_STANDARD_INFORMATION std;
    NTSTATUS                  status;

    QcLogMakeName(gQcLog.FileIndex, nameBuf, sizeof(nameBuf), &name);
    InitializeObjectAttributes(&oa, &name, OBJ_KERNEL_HANDLE | OBJ_CASE_INSENSITIVE, gQcLog.Dir, NULL);
    status = ZwCreateFile
    (
        &gQcLog.File,
        FILE_APPEND_DATA | FILE_READ_ATTRIBUTES | SYNCHRONIZE,
        &oa, &iosb, NULL, FILE_ATTRIBUTE_NORMAL,
        FILE_SHARE_READ, FILE_OPEN_IF,
        FILE_NON_DIRECTORY_FILE | FILE_SYNCHRONOUS_IO_NONALERT | FILE_OPEN_REPARSE_POINT,
        NULL, 0
    );
    if (!NT_SUCCESS(status))
    {
        gQcLog.File = NULL;
        return status;
    }

    gQcLog.FileSize = 0;
    if (NT_SUCCESS(ZwQueryInformationFile(gQcLog.File, &iosb, &std, sizeof(std), FileStandardInformation)))
    {
        gQcLog.FileSize = (ULONGLONG)std.EndOfFile.QuadPart;
    }
    return STATUS_SUCCESS;
}

static VOID QcLogDeleteIndex(ULONG Index)
{
    WCHAR             nameBuf[64];
    UNICODE_STRING    name;
    OBJECT_ATTRIBUTES oa;

    QcLogMakeName(Index, nameBuf, sizeof(nameBuf), &name);
    InitializeObjectAttributes(&oa, &name, OBJ_KERNEL_HANDLE | OBJ_CASE_INSENSITIVE, gQcLog.Dir, NULL);
    (VOID)ZwDeleteFile(&oa);  // best effort; may fail if a reader holds it open
}

// Close current file and move to the next index, enforcing the file-count cap.
static VOID QcLogRotate(VOID)
{
    if (gQcLog.File != NULL)
    {
        ZwClose(gQcLog.File);
        gQcLog.File = NULL;
    }
    gQcLog.FileIndex++;
    if (gQcLog.FileIndex > QCLOG_MAX_FILES)
    {
        QcLogDeleteIndex(gQcLog.FileIndex - QCLOG_MAX_FILES);
    }
}

static BOOLEAN QcLogEnsureOpen(VOID)
{
    if (gQcLog.File != NULL)
    {
        return TRUE;
    }
    if (gQcLog.Disabled)
    {
        return FALSE;
    }
    if (gQcLog.Dir == NULL)
    {
        if (!NT_SUCCESS(QcLogOpenDir()))
        {
            return FALSE;
        }
        if (gQcLog.FileIndex == 0)
        {
            gQcLog.FileIndex = QcLogFindLastIndex();
            if (gQcLog.FileIndex == 0)
            {
                gQcLog.FileIndex = 1;
            }
        }
    }
    if (!NT_SUCCESS(QcLogOpenFile()))
    {
        return FALSE;
    }
    if (gQcLog.FileSize >= QCLOG_MAX_FILE_SIZE)
    {
        QcLogRotate();
        return NT_SUCCESS(QcLogOpenFile());
    }
    return TRUE;
}

static VOID QcLogWriteBytes(PCSTR Buffer, ULONG Length)
{
    IO_STATUS_BLOCK iosb;
    LARGE_INTEGER   offset;

    if (!QcLogEnsureOpen())
    {
        return;
    }
    offset.HighPart = -1;
    offset.LowPart = FILE_WRITE_TO_END_OF_FILE;
    if (NT_SUCCESS(ZwWriteFile(gQcLog.File, NULL, NULL, NULL, &iosb, (PVOID)Buffer, Length, &offset, NULL)))
    {
        gQcLog.FileSize += Length;
    }
    if (gQcLog.FileSize >= QCLOG_MAX_FILE_SIZE)
    {
        QcLogRotate();
    }
}

// Write one worker-formatted line (no header) to WPP and the file.
static VOID QcLogWriteRawLine(PCHAR Line, size_t BufSize)
{
    size_t len = strlen(Line);

    if (len + 2 >= BufSize)
    {
        len = BufSize - 3;
        Line[len] = 0;
    }
#ifdef EVENT_TRACING
    QCSER_DbgPrintG(QCSER_DBG_MASK_CONTROL, QCSER_DBG_LEVEL_INFO, ("%s", Line));
#endif
    Line[len] = '\r';
    Line[len + 1] = '\n';
    QcLogWriteBytes(Line, (ULONG)(len + 2));
}

/****************************************************************************
 * Event decoding (worker thread only)
 ****************************************************************************/
static PCSTR QcLogIoctlName(ULONG Code)
{
    switch (Code)
    {
        case IOCTL_SERIAL_SET_BAUD_RATE:     return "SET_BAUD_RATE";
        case IOCTL_SERIAL_GET_BAUD_RATE:     return "GET_BAUD_RATE";
        case IOCTL_SERIAL_SET_QUEUE_SIZE:    return "SET_QUEUE_SIZE";
        case IOCTL_SERIAL_SET_LINE_CONTROL:  return "SET_LINE_CONTROL";
        case IOCTL_SERIAL_GET_LINE_CONTROL:  return "GET_LINE_CONTROL";
        case IOCTL_SERIAL_SET_BREAK_ON:      return "SET_BREAK_ON";
        case IOCTL_SERIAL_SET_BREAK_OFF:     return "SET_BREAK_OFF";
        case IOCTL_SERIAL_IMMEDIATE_CHAR:    return "IMMEDIATE_CHAR";
        case IOCTL_SERIAL_SET_TIMEOUTS:      return "SET_TIMEOUTS";
        case IOCTL_SERIAL_GET_TIMEOUTS:      return "GET_TIMEOUTS";
        case IOCTL_SERIAL_SET_DTR:           return "SET_DTR";
        case IOCTL_SERIAL_CLR_DTR:           return "CLR_DTR";
        case IOCTL_SERIAL_RESET_DEVICE:      return "RESET_DEVICE";
        case IOCTL_SERIAL_SET_RTS:           return "SET_RTS";
        case IOCTL_SERIAL_CLR_RTS:           return "CLR_RTS";
        case IOCTL_SERIAL_SET_XOFF:          return "SET_XOFF";
        case IOCTL_SERIAL_SET_XON:           return "SET_XON";
        case IOCTL_SERIAL_GET_WAIT_MASK:     return "GET_WAIT_MASK";
        case IOCTL_SERIAL_SET_WAIT_MASK:     return "SET_WAIT_MASK";
        case IOCTL_SERIAL_WAIT_ON_MASK:      return "WAIT_ON_MASK";
        case IOCTL_SERIAL_PURGE:             return "PURGE";
        case IOCTL_SERIAL_GET_CHARS:         return "GET_CHARS";
        case IOCTL_SERIAL_SET_CHARS:         return "SET_CHARS";
        case IOCTL_SERIAL_GET_HANDFLOW:      return "GET_HANDFLOW";
        case IOCTL_SERIAL_SET_HANDFLOW:      return "SET_HANDFLOW";
        case IOCTL_SERIAL_GET_MODEMSTATUS:   return "GET_MODEMSTATUS";
        case IOCTL_SERIAL_GET_COMMSTATUS:    return "GET_COMMSTATUS";
        case IOCTL_SERIAL_XOFF_COUNTER:      return "XOFF_COUNTER";
        case IOCTL_SERIAL_GET_PROPERTIES:    return "GET_PROPERTIES";
        case IOCTL_SERIAL_GET_DTRRTS:        return "GET_DTRRTS";
        case IOCTL_SERIAL_LSRMST_INSERT:     return "LSRMST_INSERT";
        case IOCTL_SERIAL_GET_STATS:         return "GET_STATS";
        case IOCTL_SERIAL_CLEAR_STATS:       return "CLEAR_STATS";
        case IOCTL_QCSER_LOG_DUMP:           return "QCSER_LOG_DUMP";
        default:                             return NULL;
    }
}

// Decode one event into Out (no line prefix).
static VOID QcLogDecodeEvent(PQCLOG_EVT e, PSTR Out, size_t OutSize)
{
    static const CHAR digits[] = "0123456789ABCDEF";
    CHAR  hex[(QCLOG_HIST_DATA * 3) + 1];
    CHAR  asc[QCLOG_HIST_DATA + 1];
    ULONG cap, j;

    switch (e->Code)
    {
        case QCLOG_DIR_RX:
        case QCLOG_DIR_TX:
        case QCLOG_DIR_INT:
        case QCLOG_DIR_ZLP:
            cap = min((ULONG)e->CapLen, (ULONG)QCLOG_HIST_DATA);
            for (j = 0; j < cap; j++)
            {
                UCHAR b = e->u.Data[j];
                hex[(j * 3)] = ' ';
                hex[(j * 3) + 1] = digits[b >> 4];
                hex[(j * 3) + 2] = digits[b & 0xF];
                asc[j] = ((b >= 0x20) && (b < 0x7F)) ? (CHAR)b : '.';
            }
            hex[cap * 3] = 0;
            asc[cap] = 0;
            RtlStringCbPrintfA(Out, OutSize, "%-3s URB len=%lu st=0x%x usbd=0x%x%s%s%s%s%s",
                               gQcLogDirName[e->Code], e->A, (ULONG)e->Status, e->B,
                               (cap > 0) ? " |" : "", hex, (cap > 0) ? " | " : "", asc,
                               (e->A > cap) ? " ..." : "");
            break;
        case QCLOG_EV_CREATE:
            RtlStringCbPrintfA(Out, OutSize, "CREATE (open #%lu) pid=0x%x", e->B, e->A);
            break;
        case QCLOG_EV_CLOSE:
            RtlStringCbPrintfA(Out, OutSize, "CLOSE (close #%lu) pid=0x%x", e->B, e->A);
            break;
        case QCLOG_EV_IOCTL:
        {
            PCSTR  name = QcLogIoctlName(e->A);
            PSTR   c = Out;
            size_t r = OutSize;
            ULONG  v = e->u.V[0];

            if (name != NULL)
            {
                RtlStringCbPrintfExA(c, r, &c, &r, 0, "IOCTL %s", name);
            }
            else
            {
                RtlStringCbPrintfExA(c, r, &c, &r, 0, "IOCTL 0x%x", e->A);
            }
            RtlStringCbPrintfExA(c, r, &c, &r, 0, " req=%08x -> 0x%x info=%lu", e->Req, (ULONG)e->Status, e->B);
            if (NT_SUCCESS(e->Status) && (e->Status != STATUS_PENDING))
            {
                switch (e->A)
                {
                    case IOCTL_SERIAL_GET_COMMSTATUS:
                        RtlStringCbPrintfExA(c, r, &c, &r, 0, " InQ=%lu OutQ=%lu", v, e->u.V[1]);
                        break;
                    case IOCTL_SERIAL_GET_MODEMSTATUS:
                        RtlStringCbPrintfExA(c, r, &c, &r, 0, " MSR=0x%02x (CTS=%u DSR=%u RI=%u DCD=%u)", v,
                                             (v & SERIAL_MSR_CTS) ? 1 : 0, (v & SERIAL_MSR_DSR) ? 1 : 0,
                                             (v & SERIAL_MSR_RI) ? 1 : 0, (v & SERIAL_MSR_DCD) ? 1 : 0);
                        break;
                    case IOCTL_SERIAL_GET_DTRRTS:
                        RtlStringCbPrintfExA(c, r, &c, &r, 0, " DTR=%u RTS=%u",
                                             (v & SERIAL_DTR_STATE) ? 1 : 0, (v & SERIAL_RTS_STATE) ? 1 : 0);
                        break;
                    case IOCTL_SERIAL_GET_WAIT_MASK:
                        RtlStringCbPrintfExA(c, r, &c, &r, 0, " mask=0x%x", v);
                        break;
                    default:
                        break;
                }
            }
            if (e->u.V[2] > 0)
            {
                RtlStringCbPrintfExA(c, r, &c, &r, 0, " (x%lu over %lu ms)", e->u.V[2] + 1, e->u.V[3]);
            }
            break;
        }
        case QCLOG_EV_PIPE_RESET:
            RtlStringCbPrintfA(Out, OutSize, "PIPE RESET %s -> 0x%x", QCLOG_NAME(gQcLogPipeName, e->A), (ULONG)e->Status);
            break;
        case QCLOG_EV_RD_THREAD:
            RtlStringCbPrintfA(Out, OutSize, "RD-THREAD %s (ring %lu B)", QCLOG_NAME(gQcLogRdThread, e->A), e->B);
            break;
        case QCLOG_EV_WT_THREAD:
            RtlStringCbPrintfA(Out, OutSize, "WT-THREAD %s", QCLOG_NAME(gQcLogWtThread, e->A));
            break;
        case QCLOG_EV_INT_THREAD:
            RtlStringCbPrintfA(Out, OutSize, "INT-THREAD %s", QCLOG_NAME(gQcLogIntThread, e->A));
            break;
        case QCLOG_EV_URB_SENT:
            RtlStringCbPrintfA(Out, OutSize, "RX URBs sent %lu/%lu", e->A, e->B);
            break;
        case QCLOG_EV_URB_RESEND_ERR:
            RtlStringCbPrintfA(Out, OutSize, "RX URB resend FAILED req=%08x -> 0x%x (err count %lu)", e->Req, (ULONG)e->Status, e->A);
            break;
        case QCLOG_EV_READ_QUEUED:
        {
            PSTR   c = Out;
            size_t r = OutSize;
            RtlStringCbPrintfExA(c, r, &c, &r, 0, "READ req=%08x len=%lu waiting (timeout case %lu, %s %lu ms)",
                                 e->Req, e->A, e->B, e->u.V[0] ? "RI gap" : "total", e->u.V[1]);
            if (e->u.V[2] > 0)
            {
                RtlStringCbPrintfExA(c, r, &c, &r, 0, " -> timed out x%lu over %lu ms (0 B each, re-queued each time)",
                                     e->u.V[2], e->u.V[3]);
            }
            if (e->CapLen == 1)
            {
                RtlStringCbPrintfExA(c, r, &c, &r, 0, " -> then timeout fired");
            }
            else if (e->CapLen == 2)
            {
                RtlStringCbPrintfExA(c, r, &c, &r, 0, " -> then timed out, 0 B returned");
            }
            else if (e->CapLen == 3)
            {
                RtlStringCbPrintfExA(c, r, &c, &r, 0, " -> then timed out, 0 B returned, next read arrived");
            }
            break;
        }
        case QCLOG_EV_READ_DONE:
            if (e->u.V[2] > 0)
            {
                RtlStringCbPrintfA(Out, OutSize, "READ x%lu (len %lu each) done %lu B total via %s -> 0x%x over %lu ms (ring left %lu B)",
                                   e->u.V[2] + 1, e->B, e->A, QCLOG_NAME(gQcLogRdPath, e->u.V[0]), (ULONG)e->Status,
                                   e->u.V[3], e->u.V[1]);
            }
            else if ((e->Req == 0) && (e->Status == STATUS_TIMEOUT))
            {
                RtlStringCbPrintfA(Out, OutSize, "READ timed out, 0 B returned -> 0x%x (ring left %lu B)",
                                   (ULONG)e->Status, e->u.V[1]);
            }
            else
            {
                RtlStringCbPrintfA(Out, OutSize, "READ req=%08x done %lu/%lu via %s -> 0x%x (ring left %lu B)",
                                   e->Req, e->A, e->B, QCLOG_NAME(gQcLogRdPath, e->u.V[0]), (ULONG)e->Status, e->u.V[1]);
            }
            break;
        case QCLOG_EV_RING_STALL:
            RtlStringCbPrintfA(Out, OutSize, "RX RING FULL: %lu B held in URB, ring free %lu B", e->A, e->B);
            break;
        case QCLOG_EV_WRITE_REQ:
            RtlStringCbPrintfA(Out, OutSize, "WRITE req=%08x len=%lu timeout=%lums in-flight=%lu -> 0x%x",
                               e->Req, e->A, e->B, e->u.V[0], (ULONG)e->Status);
            break;
        case QCLOG_EV_WOM_DONE:
            RtlStringCbPrintfA(Out, OutSize, "WAIT_ON_MASK req=%08x done events=0x%x -> 0x%x", e->Req, e->A, (ULONG)e->Status);
            break;
        case QCLOG_EV_D0:
            RtlStringCbPrintfA(Out, OutSize, e->A ? "D0 ENTRY from D%lu" : "D0 EXIT to D%lu", e->B);
            break;
        case QCLOG_EV_TX_EPISODE:
            RtlStringCbPrintfA(Out, OutSize, "RETRIES FOLDED (write-failure episode, over %lu ms): %lu writes of len %lu re-sent, "
                               "%lu failed again -> 0x%x (same data as last TX shown), %lu reads timed out 0 B, %lu write-thread wake-ups",
                               e->u.V[2], e->B, e->u.V[3], e->A, (ULONG)e->Status, e->u.V[0], e->u.V[1]);
            break;
        case QCLOG_EV_RD_NO_PENDING:
            RtlStringCbPrintfA(Out, OutSize, "READ timer fired, no read pending (cancelled by app?) (ring %lu B)", e->B);
            break;
        default:
            RtlStringCbPrintfA(Out, OutSize, "event %u A=0x%x B=0x%x C=0x%x D=0x%x st=0x%x",
                               (ULONG)e->Code, e->A, e->B, e->u.V[0], e->u.V[1], (ULONG)e->Status);
            break;
    }
}

// Local wall time of an event, reconstructed from its QPC relative to the snapshot.
static VOID QcLogSnapTime(PQCLOG_HIST_SNAP Snap, LONGLONG Qpc, PTIME_FIELDS Tf, PULONG Micro)
{
    ULONGLONG     us = 0;
    LARGE_INTEGER t;

    if ((Snap->Freq > 0) && (Snap->SnapQpc >= Qpc))
    {
        ULONGLONG d = (ULONGLONG)(Snap->SnapQpc - Qpc);
        ULONGLONG f = (ULONGLONG)Snap->Freq;
        us = ((d / f) * 1000000ULL) + (((d % f) * 1000000ULL) / f);
    }
    t.QuadPart = Snap->SnapLocalTime.QuadPart - (LONGLONG)(us * 10);
    RtlTimeToTimeFields(&t, Tf);
    *Micro = (ULONG)((t.QuadPart / 10) % 1000);
}

// Replay span line, then one line per event: wall time (from QPC), sequence, decoded text.
static VOID QcLogWriteHistory(PQCLOG_HIST_SNAP Snap)
{
    CHAR        line[QCLOG_LINE_MAX];
    TIME_FIELDS tf, tl;
    ULONG       i, us;

    if (Snap->Count > 0)
    {
        PQCLOG_EVT first = &Snap->Evt[0];
        PQCLOG_EVT last = &Snap->Evt[Snap->Count - 1];
        QcLogSnapTime(Snap, first->Qpc, &tf, &us);
        QcLogSnapTime(Snap, last->Qpc, &tl, &us);
        RtlStringCbPrintfA(line, sizeof(line) - 2,
                           "    [%s] replay span: first event %02u:%02u:%02u.%03u, last event %02u:%02u:%02u.%03u (%lu ms) - "
                           "these are past events, not current activity",
                           Snap->Port, tf.Hour, tf.Minute, tf.Second, tf.Milliseconds,
                           tl.Hour, tl.Minute, tl.Second, tl.Milliseconds, QcLogMs(first->Qpc, last->Qpc, Snap->Freq));
        QcLogWriteRawLine(line, sizeof(line));
    }

    for (i = 0; i < Snap->Count; i++)
    {
        PQCLOG_EVT e = &Snap->Evt[i];
        PSTR       cursor = line;
        size_t     remaining = sizeof(line) - 2;

        QcLogSnapTime(Snap, e->Qpc, &tf, &us);
        RtlStringCbPrintfExA(cursor, remaining, &cursor, &remaining, STRSAFE_IGNORE_NULLS,
                             "    [%s] %02u:%02u:%02u.%03u.%03u #%lu ", Snap->Port,
                             tf.Hour, tf.Minute, tf.Second, tf.Milliseconds, us, e->Seq);
        QcLogDecodeEvent(e, cursor, remaining);
        if ((e->Code == QCLOG_EV_TX_EPISODE) && (Snap->Freq > 0))
        {
            // the entry is written when the fold ends; show when the folded retries actually happened
            CHAR        span[64];
            TIME_FIELDS tFirst, tLast;
            ULONG       usFirst, usLast;
            LONGLONG    lastQpc = e->Qpc - (((LONGLONG)e->Req * Snap->Freq) / 1000);
            LONGLONG    firstQpc = lastQpc - (((LONGLONG)e->u.V[2] * Snap->Freq) / 1000);

            QcLogSnapTime(Snap, firstQpc, &tFirst, &usFirst);
            QcLogSnapTime(Snap, lastQpc, &tLast, &usLast);
            if (NT_SUCCESS(RtlStringCbPrintfA(span, sizeof(span), " [from %02u:%02u:%02u.%03u to %02u:%02u:%02u.%03u]",
                                              tFirst.Hour, tFirst.Minute, tFirst.Second, tFirst.Milliseconds,
                                              tLast.Hour, tLast.Minute, tLast.Second, tLast.Milliseconds)))
            {
                RtlStringCbCatA(line, sizeof(line) - 2, span);
            }
        }
        QcLogWriteRawLine(line, sizeof(line));
    }

    RtlStringCbPrintfA(line, sizeof(line) - 2, "    [%s] === end of flow history REPLAY ===", Snap->Port);
    QcLogWriteRawLine(line, sizeof(line));
}

/****************************************************************************
 * QcLogWorker - PASSIVE_LEVEL drain thread
 ****************************************************************************/
VOID QcLogWorker(PVOID Context)
{
    LARGE_INTEGER timeout;
    LIST_ENTRY    local;
    KIRQL         oldIrql;

    UNREFERENCED_PARAMETER(Context);
    timeout.QuadPart = -10000LL * QCLOG_RETRY_MS;

    for (;;)
    {
        LONG    taken = 0;
        LONG    dropped;
        BOOLEAN stopping = (gQcLog.Stop != 0);

        if (!stopping)
        {
            KeWaitForSingleObject(&gQcLog.WorkEvent, Executive, KernelMode, FALSE, &timeout);
            stopping = (gQcLog.Stop != 0);
        }

        // detach everything queued so far
        InitializeListHead(&local);
        KeAcquireSpinLock(&gQcLog.Lock, &oldIrql);
        while (!IsListEmpty(&gQcLog.Queue))
        {
            InsertTailList(&local, RemoveHeadList(&gQcLog.Queue));
            taken++;
        }
        gQcLog.Queued = 0;
        KeReleaseSpinLock(&gQcLog.Lock, oldIrql);

        if (taken == 0)
        {
            if (stopping)
            {
                break;
            }
            continue;
        }

        if (!QcLogEnsureOpen() && !stopping && !gQcLog.Disabled)
        {
            // file system not ready yet: put records back (oldest first) and retry
            KeAcquireSpinLock(&gQcLog.Lock, &oldIrql);
            while (!IsListEmpty(&local))
            {
                InsertHeadList(&gQcLog.Queue, RemoveTailList(&local));
            }
            gQcLog.Queued += taken;
            KeReleaseSpinLock(&gQcLog.Lock, oldIrql);
            continue;
        }

        dropped = InterlockedExchange(&gQcLog.Dropped, 0);
        if (dropped > 0)
        {
            CHAR marker[64];
            if (NT_SUCCESS(RtlStringCbPrintfA(marker, sizeof(marker), "*** %ld messages dropped ***\r\n", dropped)))
            {
                QcLogWriteBytes(marker, (ULONG)strlen(marker));
            }
        }

        while (!IsListEmpty(&local))
        {
            PQCLOG_ENTRY entry = CONTAINING_RECORD(RemoveHeadList(&local), QCLOG_ENTRY, Link);
            QcLogWriteBytes(entry->Text, entry->Length);
            if (entry->Hist != NULL)
            {
                QcLogWriteHistory(entry->Hist);
                ExFreePoolWithTag(entry->Hist, QCLOG_TAG);
                entry->Hist = NULL;
            }
            ExFreeToLookasideListEx(&gQcLog.Lookaside, entry);
        }
    }

    if (gQcLog.File != NULL)
    {
        ZwClose(gQcLog.File);
        gQcLog.File = NULL;
    }
    if (gQcLog.Dir != NULL)
    {
        ZwClose(gQcLog.Dir);
        gQcLog.Dir = NULL;
    }
    PsTerminateSystemThread(STATUS_SUCCESS);
}

/****************************************************************************
 * QCLOG_Initialize - call from DriverEntry (PASSIVE_LEVEL). Non-fatal.
 ****************************************************************************/
_IRQL_requires_(PASSIVE_LEVEL)
NTSTATUS QCLOG_Initialize(VOID)
{
    OBJECT_ATTRIBUTES oa;
    HANDLE            hThread;
    NTSTATUS          status;

    RtlZeroMemory(&gQcLog, sizeof(gQcLog));
    KeInitializeSpinLock(&gQcLog.Lock);
    InitializeListHead(&gQcLog.Queue);
    KeInitializeEvent(&gQcLog.WorkEvent, SynchronizationEvent, FALSE);
    ExInitializeRundownProtection(&gQcLog.Rundown);

    status = ExInitializeLookasideListEx
    (
        &gQcLog.Lookaside, NULL, NULL, NonPagedPoolNx, 0,
        sizeof(QCLOG_ENTRY), QCLOG_TAG, 0
    );
    if (!NT_SUCCESS(status))
    {
        return status;
    }

    InitializeObjectAttributes(&oa, NULL, OBJ_KERNEL_HANDLE, NULL, NULL);
    status = PsCreateSystemThread(&hThread, THREAD_ALL_ACCESS, &oa, NULL, NULL, QcLogWorker, NULL);
    if (!NT_SUCCESS(status))
    {
        ExDeleteLookasideListEx(&gQcLog.Lookaside);
        return status;
    }
    status = ObReferenceObjectByHandle(hThread, THREAD_ALL_ACCESS, *PsThreadType, KernelMode,
                                       (PVOID *)&gQcLog.Thread, NULL);
    ZwClose(hThread);
    if (!NT_SUCCESS(status))
    {
        // cannot join the thread later; stop it now and fail
        InterlockedExchange(&gQcLog.Stop, 1);
        KeSetEvent(&gQcLog.WorkEvent, IO_NO_INCREMENT, FALSE);
        return status;  // lookaside intentionally leaked: worker may still reference it
    }

    InterlockedExchange(&gQcLog.Initialized, 1);
    return STATUS_SUCCESS;
}

/****************************************************************************
 * QCLOG_Uninitialize - call from driver cleanup (PASSIVE_LEVEL), before
 * WPP_CLEANUP. Flushes queued records, then releases all resources.
 ****************************************************************************/
_IRQL_requires_(PASSIVE_LEVEL)
VOID QCLOG_Uninitialize(VOID)
{
    if (InterlockedExchange(&gQcLog.Initialized, 0) == 0)
    {
        return;
    }

    // 1. block new producers and wait for in-flight ones
    ExWaitForRundownProtectionRelease(&gQcLog.Rundown);

    // 2. stop the worker; it drains the queue (incl. history snapshots) and closes the file
    InterlockedExchange(&gQcLog.Stop, 1);
    KeSetEvent(&gQcLog.WorkEvent, IO_NO_INCREMENT, FALSE);
    KeWaitForSingleObject(gQcLog.Thread, Executive, KernelMode, FALSE, NULL);
    ObDereferenceObject(gQcLog.Thread);
    gQcLog.Thread = NULL;

    // 3. no producers and no worker remain
    ExDeleteLookasideListEx(&gQcLog.Lookaside);
}
