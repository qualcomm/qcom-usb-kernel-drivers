/*====*====*====*====*====*====*====*====*====*====*====*====*====*====*====*

                          Q C D S P . C

GENERAL DESCRIPTION
    This file implements device control (IOCTL) callback for the
    wdfserial driver. It also notifies I/O worker threads that the
    state of framework queue has changed.

    Copyright (c) Qualcomm Technologies, Inc. and/or its subsidiaries.
    SPDX-License-Identifier: BSD-3-Clause

*====*====*====*====*====*====*====*====*====*====*====*====*====*====*====*/

#include "QCMAIN.h"
#include "QCDSP.h"
#include "QCSER.h"
#include "QCPNP.h"
#include "QCUTILS.h"
#include "QCLOG.h"

#ifdef EVENT_TRACING
#include "QCWPP.h"
#include "QCDSP.tmh"
#endif

#define QCDSP_LOG_IOCTL_FAIL_MAX    16   // failed-IOCTL lines per open

static const PCSTR gQcDspParity[] = { "none", "odd", "even", "mark", "space" };
static const PCSTR gQcDspStop[]   = { "1", "1.5", "2" };

// FNV-1a over the decoded text; identifies back-to-back repeats of the same control op.
static ULONG64 QcDspSig(PCSTR Text)
{
    ULONG64 h = 0xCBF29CE484222325ULL;
    while (*Text != 0)
    {
        h = (h ^ (UCHAR)*Text++) * 0x100000001B3ULL;
    }
    return h | 1;
}

/****************************************************************************
 * QcDspLogControl - every IOCTL goes into the flow ring; every SET-type
 * IOCTL is also written to the text log decoded (identical back-to-back
 * repeats collapsed). Called before completion so input buffers are valid.
 ****************************************************************************/
static VOID QcDspLogControl
(
    PDEVICE_CONTEXT pDevContext,
    WDFREQUEST      Request,
    ULONG           IoControlCode,
    NTSTATUS        status,
    ULONG_PTR       information
)
{
    CHAR    text[192];
    ULONG64 sig;

    // GET-type IOCTLs are what apps poll: record returned values, fold identical repeats
    if (NT_SUCCESS(status))
    {
        ULONG v1 = 0, v2 = 0;
        BOOLEAN isPoll = TRUE;
        switch (IoControlCode)
        {
            case IOCTL_SERIAL_GET_COMMSTATUS:
                v1 = pDevContext->SerialStatus.AmountInInQueue;
                v2 = pDevContext->SerialStatus.AmountInOutQueue;
                break;
            case IOCTL_SERIAL_GET_MODEMSTATUS:
                v1 = pDevContext->ModemStatusReg;
                break;
            case IOCTL_SERIAL_GET_DTRRTS:
                v1 = pDevContext->ModemControlReg & (SERIAL_DTR_STATE | SERIAL_RTS_STATE);
                break;
            case IOCTL_SERIAL_GET_WAIT_MASK:
                v1 = pDevContext->WaitMask;
                break;
            case IOCTL_SERIAL_GET_BAUD_RATE:
            case IOCTL_SERIAL_GET_LINE_CONTROL:
            case IOCTL_SERIAL_GET_TIMEOUTS:
            case IOCTL_SERIAL_GET_HANDFLOW:
            case IOCTL_SERIAL_GET_CHARS:
            case IOCTL_SERIAL_GET_PROPERTIES:
            case IOCTL_SERIAL_GET_STATS:
                break;
            default:
                isPoll = FALSE;
                break;
        }
        if (isPoll)
        {
            QCLOG_RecordPoll(pDevContext, IoControlCode, Request, status, (ULONG)information, v1, v2);
            return;  // GET-type IOCTLs: flow history only
        }
    }

    QCLOG_RecordEvent(pDevContext, QCLOG_EV_IOCTL, Request, status, IoControlCode, (ULONG)information, 0, 0);

    if (!NT_SUCCESS(status))
    {
        QCLOG_FlushControlRepeat(pDevContext);
        pDevContext->LogLastCtlSig = 0;
        if (InterlockedIncrement(&pDevContext->LogIoctlFailCount) <= QCDSP_LOG_IOCTL_FAIL_MAX)
        {
            QCLOG_ERROR(pDevContext, QCSER_DBG_MASK_CONTROL, "IOCTL 0x%x FAILED status: 0x%x", IoControlCode, status);
        }
        return;
    }

    text[0] = 0;
    switch (IoControlCode)
    {
        case IOCTL_SERIAL_SET_BAUD_RATE:
        {
            PSERIAL_BAUD_RATE p = NULL;
            if (NT_SUCCESS(WdfRequestRetrieveInputBuffer(Request, sizeof(SERIAL_BAUD_RATE), (PVOID *)&p, NULL)))
            {
                RtlStringCbPrintfA(text, sizeof(text), "SET_BAUD_RATE %lu", p->BaudRate);
            }
            break;
        }
        case IOCTL_SERIAL_SET_LINE_CONTROL:
        {
            PSERIAL_LINE_CONTROL p = NULL;
            if (NT_SUCCESS(WdfRequestRetrieveInputBuffer(Request, sizeof(SERIAL_LINE_CONTROL), (PVOID *)&p, NULL)))
            {
                RtlStringCbPrintfA(text, sizeof(text), "SET_LINE_CONTROL data=%u parity=%s stop=%s",
                                   (ULONG)p->WordLength,
                                   (p->Parity < RTL_NUMBER_OF(gQcDspParity)) ? gQcDspParity[p->Parity] : "?",
                                   (p->StopBits < RTL_NUMBER_OF(gQcDspStop)) ? gQcDspStop[p->StopBits] : "?");
            }
            break;
        }
        case IOCTL_SERIAL_SET_HANDFLOW:
        {
            PSERIAL_HANDFLOW h = &pDevContext->HandFlow;  // copied in by QCSER_SetHandflow
            RtlStringCbPrintfA(text, sizeof(text), "SET_HANDFLOW ctrl=0x%x replace=0x%x xon=%ld xoff=%ld (CTS=%u DSR=%u autoTX=%u autoRX=%u)",
                               h->ControlHandShake, h->FlowReplace, h->XonLimit, h->XoffLimit,
                               (h->ControlHandShake & SERIAL_CTS_HANDSHAKE) ? 1 : 0,
                               (h->ControlHandShake & SERIAL_DSR_HANDSHAKE) ? 1 : 0,
                               (h->FlowReplace & SERIAL_AUTO_TRANSMIT) ? 1 : 0,
                               (h->FlowReplace & SERIAL_AUTO_RECEIVE) ? 1 : 0);
            break;
        }
        case IOCTL_SERIAL_SET_TIMEOUTS:
        {
            PSERIAL_TIMEOUTS t = &pDevContext->Timeouts;  // copied in by QCSER_SetTimeout
            RtlStringCbPrintfA(text, sizeof(text), "SET_TIMEOUTS RI=%lu RM=%lu RC=%lu WM=%lu WC=%lu (read case %u)",
                               t->ReadIntervalTimeout, t->ReadTotalTimeoutMultiplier, t->ReadTotalTimeoutConstant,
                               t->WriteTotalTimeoutMultiplier, t->WriteTotalTimeoutConstant,
                               (ULONG)pDevContext->ReadTimeout.ucTimeoutType);
            break;
        }
        case IOCTL_SERIAL_SET_WAIT_MASK:
            RtlStringCbPrintfA(text, sizeof(text), "SET_WAIT_MASK 0x%x", pDevContext->WaitMask);
            break;
        case IOCTL_SERIAL_SET_DTR:
        case IOCTL_SERIAL_CLR_DTR:
        case IOCTL_SERIAL_SET_RTS:
        case IOCTL_SERIAL_CLR_RTS:
            RtlStringCbPrintfA(text, sizeof(text), "%s -> DTR=%u RTS=%u",
                               (IoControlCode == IOCTL_SERIAL_SET_DTR) ? "SET_DTR" :
                               (IoControlCode == IOCTL_SERIAL_CLR_DTR) ? "CLR_DTR" :
                               (IoControlCode == IOCTL_SERIAL_SET_RTS) ? "SET_RTS" : "CLR_RTS",
                               (pDevContext->ModemControlReg & SERIAL_DTR_STATE) ? 1 : 0,
                               (pDevContext->ModemControlReg & SERIAL_RTS_STATE) ? 1 : 0);
            break;
        case IOCTL_SERIAL_PURGE:
        {
            PULONG mask = NULL;
            if (NT_SUCCESS(WdfRequestRetrieveInputBuffer(Request, sizeof(ULONG), (PVOID *)&mask, NULL)))
            {
                RtlStringCbPrintfA(text, sizeof(text), "PURGE 0x%x%s%s%s%s", *mask,
                                   (*mask & SERIAL_PURGE_TXABORT) ? " TXABORT" : "", (*mask & SERIAL_PURGE_RXABORT) ? " RXABORT" : "",
                                   (*mask & SERIAL_PURGE_TXCLEAR) ? " TXCLEAR" : "", (*mask & SERIAL_PURGE_RXCLEAR) ? " RXCLEAR" : "");
            }
            break;
        }
        case IOCTL_SERIAL_SET_CHARS:
        {
            PSERIAL_CHARS c = NULL;
            if (NT_SUCCESS(WdfRequestRetrieveInputBuffer(Request, sizeof(SERIAL_CHARS), (PVOID *)&c, NULL)))
            {
                RtlStringCbPrintfA(text, sizeof(text), "SET_CHARS eof=0x%02x err=0x%02x brk=0x%02x evt=0x%02x xon=0x%02x xoff=0x%02x",
                                   c->EofChar, c->ErrorChar, c->BreakChar, c->EventChar, c->XonChar, c->XoffChar);
            }
            break;
        }
        case IOCTL_SERIAL_SET_QUEUE_SIZE:
        {
            PSERIAL_QUEUE_SIZE q = NULL;
            if (NT_SUCCESS(WdfRequestRetrieveInputBuffer(Request, sizeof(SERIAL_QUEUE_SIZE), (PVOID *)&q, NULL)))
            {
                RtlStringCbPrintfA(text, sizeof(text), "SET_QUEUE_SIZE in=%lu out=%lu", q->InSize, q->OutSize);
            }
            break;
        }
        case IOCTL_SERIAL_IMMEDIATE_CHAR:
        {
            PUCHAR ch = NULL;
            if (NT_SUCCESS(WdfRequestRetrieveInputBuffer(Request, sizeof(UCHAR), (PVOID *)&ch, NULL)))
            {
                RtlStringCbPrintfA(text, sizeof(text), "IMMEDIATE_CHAR 0x%02x", *ch);
            }
            break;
        }
        case IOCTL_SERIAL_SET_BREAK_ON:   RtlStringCbCopyA(text, sizeof(text), "SET_BREAK_ON");  break;
        case IOCTL_SERIAL_SET_BREAK_OFF:  RtlStringCbCopyA(text, sizeof(text), "SET_BREAK_OFF"); break;
        case IOCTL_SERIAL_SET_XON:        RtlStringCbCopyA(text, sizeof(text), "SET_XON");       break;
        case IOCTL_SERIAL_SET_XOFF:       RtlStringCbCopyA(text, sizeof(text), "SET_XOFF");      break;
        case IOCTL_SERIAL_RESET_DEVICE:   RtlStringCbCopyA(text, sizeof(text), "RESET_DEVICE");  break;
        case IOCTL_SERIAL_CLEAR_STATS:    RtlStringCbCopyA(text, sizeof(text), "CLEAR_STATS");   break;
        case IOCTL_SERIAL_LSRMST_INSERT:  RtlStringCbCopyA(text, sizeof(text), "LSRMST_INSERT"); break;
        default:
            return;  // GET-type IOCTLs: flow history only
    }

    if (text[0] == 0)
    {
        return;
    }
    sig = QcDspSig(text);
    if (sig == pDevContext->LogLastCtlSig)
    {
        InterlockedIncrement(&pDevContext->LogCtlRepeat);  // same op back-to-back (e.g. polling apps)
        return;
    }
    QCLOG_FlushControlRepeat(pDevContext);
    pDevContext->LogLastCtlSig = sig;
    QCLOG_INFO(pDevContext, QCSER_DBG_MASK_CONTROL, "IOCTL %s", text);
}

/****************************************************************************
 *
 * function: QCDSP_EvtIoDeviceControl
 *
 * purpose:  WDF callback for device I/O control requests. Dispatches each
 *           IOCTL to the appropriate serial or vendor-specific handler.
 *
 * arguments:Queue              = handle to the I/O queue.
 *           Request            = handle to the I/O request.
 *           OutputBufferLength = length of the output buffer in bytes.
 *           InputBufferLength  = length of the input buffer in bytes.
 *           IoControlCode      = IOCTL code identifying the operation.
 *
 * returns:  VOID
 *
 ****************************************************************************/
void QCDSP_EvtIoDeviceControl
(
    WDFQUEUE    Queue,
    WDFREQUEST  Request,
    size_t      OutputBufferLength,
    size_t      InputBufferLength,
    ULONG       IoControlCode
)
{
    NTSTATUS        status = STATUS_SUCCESS;
    ULONG_PTR       information = 0;
    PDEVICE_CONTEXT pDevContext = QCDevGetContext(WdfIoQueueGetDevice(Queue));

    QCUTIL_PrintNewLine(QCSER_DBG_MASK_CONTROL, QCSER_DBG_LEVEL_TRACE, pDevContext);
    QCSER_DbgPrint
    (
        QCSER_DBG_MASK_CONTROL,
        QCSER_DBG_LEVEL_TRACE,
        ("<%ws> CIRP: QCDSP_EvtIoDeviceControl request: 0x%p, code: 0x%x\n", pDevContext->PortName, Request, IoControlCode)
    );

    switch (IoControlCode)
    {
        case IOCTL_SERIAL_GET_STATS:
            QCSER_DbgPrint
            (
                QCSER_DBG_MASK_CONTROL,
                QCSER_DBG_LEVEL_DETAIL,
                ("<%ws> QCDSP_EvtIoDeviceControl IOCTL_SERIAL_GET_STATS buffer outsize: %llu, minsize: %llu\n", pDevContext->PortName, OutputBufferLength, sizeof(SERIALPERF_STATS))
            );
            status = QCSER_GetStats(pDevContext, Request, OutputBufferLength);
            if (NT_SUCCESS(status))
            {
                information = sizeof(SERIALPERF_STATS);
            }
            break;

        case IOCTL_SERIAL_CLEAR_STATS:
            QCSER_DbgPrint
            (
                QCSER_DBG_MASK_CONTROL,
                QCSER_DBG_LEVEL_DETAIL,
                ("<%ws> QCDSP_EvtIoDeviceControl IOCTL_SERIAL_CLEAR_STATS\n", pDevContext->PortName)
            );
            status = QCSER_ClearStats(pDevContext);
            break;

        case IOCTL_SERIAL_GET_PROPERTIES:
            QCSER_DbgPrint
            (
                QCSER_DBG_MASK_CONTROL,
                QCSER_DBG_LEVEL_DETAIL,
                ("<%ws> QCDSP_EvtIoDeviceControl IOCTL_SERIAL_GET_PROPERTIES buffer outsize: %llu, minsize: %llu\n", pDevContext->PortName, OutputBufferLength, sizeof(SERIAL_COMMPROP))
            );
            status = QCSER_GetProperties(pDevContext, Request, OutputBufferLength);
            if (NT_SUCCESS(status))
            {
                information = sizeof(SERIAL_COMMPROP);
            }
            break;

        case IOCTL_SERIAL_GET_MODEMSTATUS:
            QCSER_DbgPrint
            (
                QCSER_DBG_MASK_CONTROL,
                QCSER_DBG_LEVEL_DETAIL,
                ("<%ws> QCDSP_EvtIoDeviceControl IOCTL_SERIAL_GET_MODEMSTATUS\n", pDevContext->PortName)
            );
            status = QCSER_GetModemStatus(pDevContext, Request, OutputBufferLength);
            if (NT_SUCCESS(status))
            {
                information = sizeof(ULONG);
            }
            break;

        case IOCTL_SERIAL_GET_COMMSTATUS:
            QCSER_DbgPrint
            (
                QCSER_DBG_MASK_CONTROL,
                QCSER_DBG_LEVEL_DETAIL,
                ("<%ws> QCDSP_EvtIoDeviceControl IOCTL_SERIAL_GET_COMMSTATUS\n", pDevContext->PortName)
            );
            status = QCSER_GetCommStatus(pDevContext, Request, OutputBufferLength);
            if (NT_SUCCESS(status))
            {
                information = sizeof(SERIAL_STATUS);
            }
            break;

        case IOCTL_SERIAL_RESET_DEVICE:
            QCSER_DbgPrint
            (
                QCSER_DBG_MASK_CONTROL,
                QCSER_DBG_LEVEL_DETAIL,
                ("<%ws> QCDSP_EvtIoDeviceControl IOCTL_SERIAL_RESET_DEVICE\n", pDevContext->PortName)
            );
            status = QCSER_ResetDevice(pDevContext);
            break;

        case IOCTL_SERIAL_PURGE:
            QCSER_DbgPrint
            (
                QCSER_DBG_MASK_CONTROL,
                QCSER_DBG_LEVEL_DETAIL,
                ("<%ws> QCDSP_EvtIoDeviceControl IOCTL_SERIAL_PURGE\n", pDevContext->PortName)
            );
            status = QCSER_Purge(pDevContext, Request, InputBufferLength);
            break;

        case IOCTL_SERIAL_LSRMST_INSERT:
            QCSER_DbgPrint
            (
                QCSER_DBG_MASK_CONTROL,
                QCSER_DBG_LEVEL_DETAIL,
                ("<%ws> QCDSP_EvtIoDeviceControl IOCTL_SERIAL_LSRMST_INSERT\n", pDevContext->PortName)
            );
            status = QCSER_LsrMstInsert(pDevContext);
            if (NT_SUCCESS(status))
            {
                information = sizeof(UCHAR);
            }
            break;

        case IOCTL_SERIAL_SET_BAUD_RATE:
            QCSER_DbgPrint
            (
                QCSER_DBG_MASK_CONTROL,
                QCSER_DBG_LEVEL_DETAIL,
                ("<%ws> QCDSP_EvtIoDeviceControl IOCTL_SERIAL_SET_BAUD_RATE buffer input size: %llu, required size: %llu\n", pDevContext->PortName, InputBufferLength, sizeof(SERIAL_BAUD_RATE))
            );
            status = QCSER_SetBaudRate(pDevContext, Request, InputBufferLength);
            if (NT_SUCCESS(status))
            {
                information = sizeof(SERIAL_BAUD_RATE);
            }
            break;

        case IOCTL_SERIAL_GET_BAUD_RATE:
            QCSER_DbgPrint
            (
                QCSER_DBG_MASK_CONTROL,
                QCSER_DBG_LEVEL_DETAIL,
                ("<%ws> QCDSP_EvtIoDeviceControl IOCTL_SERIAL_GET_BAUD_RATE buffer outsize: %llu, minsize: %llu\n", pDevContext->PortName, OutputBufferLength, sizeof(SERIAL_BAUD_RATE))
            );
            status = QCSER_GetBaudRate(pDevContext, Request, OutputBufferLength);
            if (NT_SUCCESS(status))
            {
                information = sizeof(SERIAL_BAUD_RATE);
            }
            break;

        case IOCTL_SERIAL_SET_QUEUE_SIZE:
            QCSER_DbgPrint
            (
                QCSER_DBG_MASK_CONTROL,
                QCSER_DBG_LEVEL_DETAIL,
                ("<%ws> QCDSP_EvtIoDeviceControl IOCTL_SERIAL_SET_QUEUE_SIZE\n", pDevContext->PortName)
            );
            status = QCSER_SetQueueSize(pDevContext, Request, InputBufferLength);
            if (NT_SUCCESS(status))
            {
                information = sizeof(SERIAL_QUEUE_SIZE);
            }
            break;

        case IOCTL_SERIAL_GET_HANDFLOW:
            QCSER_DbgPrint
            (
                QCSER_DBG_MASK_CONTROL,
                QCSER_DBG_LEVEL_DETAIL,
                ("<%ws> QCDSP_EvtIoDeviceControl IOCTL_SERIAL_GET_HANDFLOW buffer outsize: %llu, minsize: %llu\n", pDevContext->PortName, OutputBufferLength, sizeof(SERIAL_HANDFLOW))
            );
            status = QCSER_GetHandflow(pDevContext, Request, OutputBufferLength);
            if (NT_SUCCESS(status))
            {
                information = sizeof(SERIAL_HANDFLOW);
            }
            break;

        case IOCTL_SERIAL_SET_HANDFLOW:
            QCSER_DbgPrint
            (
                QCSER_DBG_MASK_CONTROL,
                QCSER_DBG_LEVEL_DETAIL,
                ("<%ws> QCDSP_EvtIoDeviceControl IOCTL_SERIAL_SET_HANDFLOW buffer input size: %llu, required size: %llu\n", pDevContext->PortName, InputBufferLength, sizeof(SERIAL_HANDFLOW))
            );
            status = QCSER_SetHandflow(pDevContext, Request, InputBufferLength);
            if (NT_SUCCESS(status))
            {
                information = sizeof(SERIAL_HANDFLOW);
            }
            break;

        case IOCTL_SERIAL_GET_LINE_CONTROL:
            QCSER_DbgPrint
            (
                QCSER_DBG_MASK_CONTROL,
                QCSER_DBG_LEVEL_DETAIL,
                ("<%ws> QCDSP_EvtIoDeviceControl IOCTL_SERIAL_GET_LINE_CONTROL buffer outsize: %llu, minsize: %llu\n", pDevContext->PortName, OutputBufferLength, sizeof(SERIAL_LINE_CONTROL))
            );
            status = QCSER_GetLineControl(pDevContext, Request, OutputBufferLength);
            if (NT_SUCCESS(status))
            {
                information = sizeof(SERIAL_LINE_CONTROL);
            }
            break;

        case IOCTL_SERIAL_SET_LINE_CONTROL:
            QCSER_DbgPrint
            (
                QCSER_DBG_MASK_CONTROL,
                QCSER_DBG_LEVEL_DETAIL,
                ("<%ws> QCDSP_EvtIoDeviceControl IOCTL_SERIAL_SET_LINE_CONTROL buffer input size: %llu, required size: %llu\n", pDevContext->PortName, InputBufferLength, sizeof(SERIAL_LINE_CONTROL))
            );
            status = QCSER_SetLineControl(pDevContext, Request, InputBufferLength);
            if (NT_SUCCESS(status))
            {
                information = sizeof(SERIAL_LINE_CONTROL);
            }
            break;

        case IOCTL_SERIAL_SET_BREAK_ON:
            QCSER_DbgPrint
            (
                QCSER_DBG_MASK_CONTROL,
                QCSER_DBG_LEVEL_DETAIL,
                ("<%ws> QCDSP_EvtIoDeviceControl IOCTL_SERIAL_SET_BREAK_ON\n", pDevContext->PortName)
            );
            status = QCSER_SetBreak(pDevContext, 0xFFFF);
            break;

        case IOCTL_SERIAL_SET_BREAK_OFF:
            QCSER_DbgPrint
            (
                QCSER_DBG_MASK_CONTROL,
                QCSER_DBG_LEVEL_DETAIL,
                ("<%ws> QCDSP_EvtIoDeviceControl IOCTL_SERIAL_SET_BREAK_OFF\n", pDevContext->PortName)
            );
            status = QCSER_SetBreak(pDevContext, 0);
            break;

        case IOCTL_SERIAL_GET_TIMEOUTS:
            QCSER_DbgPrint
            (
                QCSER_DBG_MASK_CONTROL,
                QCSER_DBG_LEVEL_DETAIL,
                ("<%ws> QCDSP_EvtIoDeviceControl IOCTL_SERIAL_GET_TIMEOUTS buffer outsize: %llu, minsize: %llu\n", pDevContext->PortName, OutputBufferLength, sizeof(SERIAL_TIMEOUTS))
            );
            status = QCSER_GetTimeout(pDevContext, Request, OutputBufferLength);
            if (NT_SUCCESS(status))
            {
                information = sizeof(SERIAL_TIMEOUTS);
            }
            break;

        case IOCTL_SERIAL_SET_TIMEOUTS:
            QCSER_DbgPrint
            (
                QCSER_DBG_MASK_CONTROL,
                QCSER_DBG_LEVEL_DETAIL,
                ("<%ws> QCDSP_EvtIoDeviceControl IOCTL_SERIAL_SET_TIMEOUTS buffer input size: %llu, required size: %llu\n", pDevContext->PortName, InputBufferLength, sizeof(SERIAL_TIMEOUTS))
            );
            status = QCSER_SetTimeout(pDevContext, Request, InputBufferLength);
            if (NT_SUCCESS(status))
            {
                information = sizeof(SERIAL_TIMEOUTS);
            }
            break;

        case IOCTL_SERIAL_IMMEDIATE_CHAR:
            QCSER_DbgPrint
            (
                QCSER_DBG_MASK_CONTROL,
                QCSER_DBG_LEVEL_DETAIL,
                ("<%ws> QCDSP_EvtIoDeviceControl IOCTL_SERIAL_IMMEDIATE_CHAR\n", pDevContext->PortName)
            );
            status = QCSER_ImmediateChar(pDevContext, Request, InputBufferLength);
            if (NT_SUCCESS(status))
            {
                information = sizeof(UCHAR);
            }
            break;

        case IOCTL_SERIAL_XOFF_COUNTER:
            QCSER_DbgPrint
            (
                QCSER_DBG_MASK_CONTROL,
                QCSER_DBG_LEVEL_DETAIL,
                ("<%ws> QCDSP_EvtIoDeviceControl IOCTL_SERIAL_XOFF_COUNTER\n", pDevContext->PortName)
            );
            status = QCSER_XoffCounter(pDevContext);
            break;

        case IOCTL_SERIAL_SET_DTR:
            QCSER_DbgPrint
            (
                QCSER_DBG_MASK_CONTROL,
                QCSER_DBG_LEVEL_DETAIL,
                ("<%ws> QCDSP_EvtIoDeviceControl IOCTL_SERIAL_SET_DTR\n", pDevContext->PortName)
            );
            status = QCSER_SerialSetDtr(pDevContext);
            break;

        case IOCTL_SERIAL_CLR_DTR:
            QCSER_DbgPrint
            (
                QCSER_DBG_MASK_CONTROL,
                QCSER_DBG_LEVEL_DETAIL,
                ("<%ws> QCDSP_EvtIoDeviceControl IOCTL_SERIAL_CLR_DTR\n", pDevContext->PortName)
            );
            status = QCSER_SerialClrDtr(pDevContext);
            break;

        case IOCTL_SERIAL_SET_RTS:
            QCSER_DbgPrint
            (
                QCSER_DBG_MASK_CONTROL,
                QCSER_DBG_LEVEL_DETAIL,
                ("<%ws> QCDSP_EvtIoDeviceControl IOCTL_SERIAL_SET_RTS\n", pDevContext->PortName)
            );
            status = QCSER_SerialSetRts(pDevContext);
            break;

        case IOCTL_SERIAL_CLR_RTS:
            QCSER_DbgPrint
            (
                QCSER_DBG_MASK_CONTROL,
                QCSER_DBG_LEVEL_DETAIL,
                ("<%ws> QCDSP_EvtIoDeviceControl IOCTL_SERIAL_SET_RTS\n", pDevContext->PortName)
            );
            status = QCSER_SerialClrRts(pDevContext);
            break;

        case IOCTL_SERIAL_GET_DTRRTS:
            QCSER_DbgPrint
            (
                QCSER_DBG_MASK_CONTROL,
                QCSER_DBG_LEVEL_DETAIL,
                ("<%ws> QCDSP_EvtIoDeviceControl IOCTL_SERIAL_GET_DTRRTS buffer outsize: %llu, minsize: %llu\n", pDevContext->PortName, OutputBufferLength, sizeof(ULONG))
            );
            status = QCSER_GetDtrRts(pDevContext, Request, OutputBufferLength);
            if (NT_SUCCESS(status))
            {
                information = sizeof(ULONG);
            }
            break;

        case IOCTL_SERIAL_SET_XON:
            QCSER_DbgPrint
            (
                QCSER_DBG_MASK_CONTROL,
                QCSER_DBG_LEVEL_DETAIL,
                ("<%ws> QCDSP_EvtIoDeviceControl IOCTL_SERIAL_SET_XON\n", pDevContext->PortName)
            );
            status = QCSER_SetXon(pDevContext);
            break;

        case IOCTL_SERIAL_SET_XOFF:
            QCSER_DbgPrint
            (
                QCSER_DBG_MASK_CONTROL,
                QCSER_DBG_LEVEL_DETAIL,
                ("<%ws> QCDSP_EvtIoDeviceControl IOCTL_SERIAL_SET_XOFF\n", pDevContext->PortName)
            );
            status = QCSER_SetXoff(pDevContext);
            break;

        case IOCTL_SERIAL_GET_WAIT_MASK:
            QCSER_DbgPrint
            (
                QCSER_DBG_MASK_CONTROL,
                QCSER_DBG_LEVEL_DETAIL,
                ("<%ws> QCDSP_EvtIoDeviceControl IOCTL_SERIAL_GET_WAIT_MASK\n", pDevContext->PortName)
            );
            status = QCSER_GetWaitMask(pDevContext, Request, OutputBufferLength);
            if (NT_SUCCESS(status))
            {
                information = sizeof(ULONG);
            }
            break;

        case IOCTL_SERIAL_SET_WAIT_MASK:
            QCSER_DbgPrint
            (
                QCSER_DBG_MASK_CONTROL,
                QCSER_DBG_LEVEL_DETAIL,
                ("<%ws> QCDSP_EvtIoDeviceControl IOCTL_SERIAL_SET_WAIT_MASK\n", pDevContext->PortName)
            );
            status = QCSER_SetWaitMask(pDevContext, Request, InputBufferLength);
            if (NT_SUCCESS(status))
            {
                information = sizeof(ULONG);
            }
            break;

        case IOCTL_SERIAL_WAIT_ON_MASK:
            QCSER_DbgPrint
            (
                QCSER_DBG_MASK_CONTROL,
                QCSER_DBG_LEVEL_DETAIL,
                ("<%ws> QCDSP_EvtIoDeviceControl IOCTL_SERIAL_WAIT_ON_MASK\n", pDevContext->PortName)
            );
            status = QCSER_WaitOnMask(pDevContext, Request, OutputBufferLength);
            if (status == STATUS_PENDING)
            {
                // wait for events to complete this request
                KeSetEvent(&pDevContext->ReadThreadScanWaitMaskEvent, IO_NO_INCREMENT, FALSE);
                goto exit;
            }
            break;

        case IOCTL_SERIAL_GET_CHARS:
            QCSER_DbgPrint
            (
                QCSER_DBG_MASK_CONTROL,
                QCSER_DBG_LEVEL_DETAIL,
                ("<%ws> QCDSP_EvtIoDeviceControl IOCTL_SERIAL_GET_CHARS buffer outsize: %llu, minsize: %llu\n", pDevContext->PortName, OutputBufferLength, sizeof(SERIAL_CHARS))
            );
            status = QCSER_GetChars(pDevContext, Request, OutputBufferLength);
            if (NT_SUCCESS(status))
            {
                information = sizeof(SERIAL_CHARS);
            }
            break;

        case IOCTL_SERIAL_SET_CHARS:
            QCSER_DbgPrint
            (
                QCSER_DBG_MASK_CONTROL,
                QCSER_DBG_LEVEL_DETAIL,
                ("<%ws> QCDSP_EvtIoDeviceControl IOCTL_SERIAL_SET_CHARS buffer input size: %llu, required size: %llu\n", pDevContext->PortName, InputBufferLength, sizeof(SERIAL_CHARS))
            );
            status = QCSER_SetChars(pDevContext, Request, InputBufferLength);
            if (NT_SUCCESS(status))
            {
                information = sizeof(SERIAL_CHARS);
            }
            break;

        case IOCTL_QCUSB_SET_DBG_UMSK:
            QCSER_DbgPrint
            (
                QCSER_DBG_MASK_CONTROL,
                QCSER_DBG_LEVEL_DETAIL,
                ("<%ws> QCDSP_EvtIoDeviceControl IOCTL_QCUSB_SET_DBG_UMSK\n", pDevContext->PortName)
            );
            status = QCSER_SetDebugMask(pDevContext, Request, InputBufferLength);
            if (NT_SUCCESS(status))
            {
                information = sizeof(ULONG);
            }
            break;

        case IOCTL_QCOMSER_WAIT_NOTIFY:
            QCSER_DbgPrint
            (
                QCSER_DBG_MASK_CONTROL,
                QCSER_DBG_LEVEL_DETAIL,
                ("<%ws> QCDSP_EvtIoDeviceControl IOCTL_QCOMSER_WAIT_NOTIFY\n", pDevContext->PortName)
            );
            status = QCSER_WaitOnDeviceRemoval(pDevContext, Request, OutputBufferLength);
            if (status == STATUS_PENDING)
            {
                goto exit;
            }
            break;

        case IOCTL_QCUSB_QCDEV_NOTIFY:
            QCSER_DbgPrint
            (
                QCSER_DBG_MASK_CONTROL,
                QCSER_DBG_LEVEL_DETAIL,
                ("<%ws> QCDSP_EvtIoDeviceControl IOCTL_QCUSB_QCDEV_NOTIFY\n", pDevContext->PortName)
            );
            status = QCSER_WaitOnDeviceRemoval(pDevContext, Request, OutputBufferLength);
            if (status == STATUS_PENDING)
            {
                goto exit;
            }
            break;

        case IOCTL_QCOMSER_DRIVER_ID:
            QCSER_DbgPrint
            (
                QCSER_DBG_MASK_CONTROL,
                QCSER_DBG_LEVEL_DETAIL,
                ("<%ws> QCDSP_EvtIoDeviceControl IOCTL_QCOMSER_DRIVER_ID\n", pDevContext->PortName)
            );
            status = QCSER_GetDriverGUIDString(pDevContext, Request, OutputBufferLength);
            break;

        case IOCTL_QCSER_GET_SERVICE_KEY:
            QCSER_DbgPrint
            (
                QCSER_DBG_MASK_CONTROL,
                QCSER_DBG_LEVEL_DETAIL,
                ("<%ws> QCDSP_EvtIoDeviceControl IOCTL_QCSER_GET_SERVICE_KEY\n", pDevContext->PortName)
            );
            status = QCSER_GetServiceKey(pDevContext, Request, OutputBufferLength);
            break;

        case IOCTL_QCDEV_REQUEST_DEVICEID:
            QCSER_DbgPrint
            (
                QCSER_DBG_MASK_CONTROL,
                QCSER_DBG_LEVEL_DETAIL,
                ("<%ws> QCDSP_EvtIoDeviceControl IOCTL_QCDEV_REQUEST_DEVICEID\n", pDevContext->PortName)
            );
            // do nothing but forward request to lower level driver
            status = QCSER_GetDeviceId(pDevContext, Request);
            if (status == STATUS_PENDING)
            {
                goto exit;
            }
            break;

#ifdef QCUSB_MUX_PROTOCOL
        case IOCTL_QCUSB_SET_SESSION_TOTAL:
            QCSER_DbgPrint
            (
                QCSER_DBG_MASK_CONTROL,
                QCSER_DBG_LEVEL_DETAIL,
                ("<%ws> QCDSP_EvtIoDeviceControl IOCTL_QCUSB_SET_SESSION_TOTAL\n", pDevContext->PortName)
            );
            status = QCSER_SetSessionTotal(pDevContext, Request, InputBufferLength);
            if (NT_SUCCESS(status))
            {
                information = sizeof(LONGLONG);
            }
            break;

        case IOCTL_VIUSB_CONFIG_DEVICE:
            QCSER_DbgPrint
            (
                QCSER_DBG_MASK_CONTROL,
                QCSER_DBG_LEVEL_DETAIL,
                ("<%ws> QCDSP_EvtIoDeviceControl IOCTL_VIUSB_CONFIG_DEVICE\n", pDevContext->PortName)
            );
            status = QCSER_ViUsbConfigDevice(pDevContext, Request, InputBufferLength);
            if (NT_SUCCESS(status))
            {
                information = sizeof(VI_CONFIG);
            }
            break;
#endif // QCUSB_MUX_PROTOCOL

        case IOCTL_QCSER_LOG_DUMP:
            // on-demand history + stats; rate limited so a caller cannot crowd out critical lines
            QCLOG_DumpHistory(pDevContext, "ioctl request", FALSE);
            status = STATUS_SUCCESS;
            break;

        case IOCTL_QCUSB_SYSTEM_POWER:
        case IOCTL_QCUSB_DEVICE_POWER:
        case IOCTL_QCUSB_SEND_CONTROL:
        case IOCTL_QCUSB_CDC_SEND_ENCAPSULATED:
        default:
            QCSER_DbgPrint
            (
                QCSER_DBG_MASK_CONTROL,
                QCSER_DBG_LEVEL_DETAIL,
                ("<%ws> QCDSP_EvtIoDeviceControl UNSUPPORTED IOCTL code: 0x%x\n", pDevContext->PortName, IoControlCode)
            );
            status = STATUS_NOT_SUPPORTED;
            break;
    }

    QcDspLogControl(pDevContext, Request, IoControlCode, status, information);
    WdfRequestCompleteWithInformation(Request, status, information);

exit:
    if (status == STATUS_PENDING)
    {
        // WAIT_ON_MASK / notify / device-id: completion is recorded where they finish
        QCLOG_RecordEvent(pDevContext, QCLOG_EV_IOCTL, Request, STATUS_PENDING, IoControlCode, 0, 0, 0);
    }
    QCSER_DbgPrint
    (
        QCSER_DBG_MASK_CONTROL,
        QCSER_DBG_LEVEL_TRACE,
        ("<%ws> QCDSP_EvtIoDeviceControl request 0x%p completed with status: 0x%x, infomation: %llu\n", pDevContext->PortName, Request, status, information)
    );
}

/****************************************************************************
 *
 * function: QCDSP_EvtIoReadQueueReady
 *
 * purpose:  WDF ready-notify callback for the read queue. Signals the read
 *           thread that a new read request has arrived.
 *
 * arguments:Queue   = handle to the read I/O queue.
 *           Context = pointer to the device context.
 *
 * returns:  VOID
 *
 ****************************************************************************/
void QCDSP_EvtIoReadQueueReady
(
    WDFQUEUE   Queue,
    WDFCONTEXT Context
)
{
    UNREFERENCED_PARAMETER(Queue);
    PDEVICE_CONTEXT pDevContext = Context;

    QCUTIL_PrintNewLine(QCSER_DBG_MASK_CONTROL, QCSER_DBG_LEVEL_TRACE, pDevContext);
    QCSER_DbgPrint
    (
        QCSER_DBG_MASK_READ,
        (QCSER_DBG_LEVEL_TRACE),
        ("<%ws> RIRP: QCDSP_EvtIoReadQueueReady device function: %lu\n", pDevContext->PortName, pDevContext->DeviceFunction)
    );

#ifdef QCUSB_MUX_PROTOCOL
    if (pDevContext->DeviceFunction == QCUSB_DEV_FUNC_VI)
    {
        KeSetEvent(&pDevContext->SessionTotalSetEvent, IO_NO_INCREMENT, FALSE);
    }
    else
#endif
    {
        KeSetEvent(&pDevContext->ReadRequestArriveEvent, IO_NO_INCREMENT, FALSE);
    }
}

/****************************************************************************
 *
 * function: QCDSP_EvtIoWriteQueueReady
 *
 * purpose:  WDF ready-notify callback for the write queue. Signals the write
 *           thread that a new write request has arrived.
 *
 * arguments:Queue   = handle to the write I/O queue.
 *           Context = pointer to the device context.
 *
 * returns:  VOID
 *
 ****************************************************************************/
void QCDSP_EvtIoWriteQueueReady
(
    WDFQUEUE   Queue,
    WDFCONTEXT Context
)
{
    UNREFERENCED_PARAMETER(Queue);
    PDEVICE_CONTEXT pDevContext = Context;

    QCUTIL_PrintNewLine(QCSER_DBG_MASK_CONTROL, QCSER_DBG_LEVEL_TRACE, pDevContext);
    QCSER_DbgPrint
    (
        QCSER_DBG_MASK_WRITE,
        (QCSER_DBG_LEVEL_TRACE),
        ("<%ws> WIRP: QCDSP_EvtIoWriteQueueReady\n", pDevContext->PortName)
    );

    KeSetEvent(&pDevContext->WriteRequestArriveEvent, IO_NO_INCREMENT, FALSE);
}
