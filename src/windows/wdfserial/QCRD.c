/*====*====*====*====*====*====*====*====*====*====*====*====*====*====*====*

                          Q C R D . C

GENERAL DESCRIPTION
    This file implements the USB bulk-IN read pipeline for the wdfserial
    driver. It provides the read handler thread, URB creation and recycling,
    read request dispatching and completion, ring buffer data flow, read
    timeout management via a kernel DPC timer, wait-mask scanning, and
    read queue cleanup on device removal.

    Copyright (c) Qualcomm Technologies, Inc. and/or its subsidiaries.
    SPDX-License-Identifier: BSD-3-Clause

*====*====*====*====*====*====*====*====*====*====*====*====*====*====*====*/

#include "QCRD.h"
#include "QCLOG.h"
#include "QCUTILS.h"
#include "QCSER.h"

#ifdef EVENT_TRACING
#include "QCWPP.h"
#include "QCRD.tmh"
#endif

/****************************************************************************
 *
 * function: QCRD_ScanForWaitMask
 *
 * purpose:  Scans the receive ring buffer for characters matching the
 *           current wait mask (RXCHAR and RXFLAG events) and signals
 *           the UART state accordingly.
 *
 * arguments:pDevContext  = pointer to the device context.
 *           ucEventChar  = the special event character to watch for.
 *           ulWaitMask   = bitmask of serial events to monitor.
 *
 * returns:  VOID
 *
 ****************************************************************************/
VOID QCRD_ScanForWaitMask
(
    PDEVICE_CONTEXT pDevContext,
    UCHAR ucEventChar,
    ULONG ulWaitMask
)
{
    USHORT usNewUartState = 0;

    QCSER_DbgPrint
    (
        QCSER_DBG_MASK_CONTROL,
        QCSER_DBG_LEVEL_TRACE,
        ("<%ws> QCRD_ScanForWaitMask event char: 0x%x, waitMask: 0x%x\n", pDevContext->PortName, ucEventChar, ulWaitMask)
    );

    if (QCUTIL_RingBufferBytesUsed(&pDevContext->ReadRingBuffer) > 0)
    {
        // If event: signal when any char has been received
        if ((ulWaitMask & SERIAL_EV_RXCHAR) != 0)
        {
            usNewUartState |= SERIAL_EV_RXCHAR;
        }

        // If event: signal when particular char has been received
        if (((ulWaitMask & SERIAL_EV_RXFLAG) != 0) && (ucEventChar != 0))
        {
            CHAR output;
            for (size_t offset = 0; QCUTIL_RingBufferReadByte(&pDevContext->ReadRingBuffer, &output, offset); offset++)
            {
                if (output == ucEventChar)
                {
                    usNewUartState |= SERIAL_EV_RXFLAG;
                    break;
                }
            }
        }

        if (usNewUartState & SERIAL_EV_RXCHAR || usNewUartState & SERIAL_EV_RXFLAG)
        {
            QCSER_DbgPrint
            (
                QCSER_DBG_MASK_CONTROL,
                QCSER_DBG_LEVEL_TRACE,
                ("<%ws> QCRD_ScanForWaitMask new uart state: 0x%x, event char: 0x%x, wait mask: 0x%x\n",
                pDevContext->PortName, usNewUartState, ucEventChar, ulWaitMask)
            );
            QCSER_ProcessNewUartState(pDevContext, usNewUartState, usNewUartState);
        }
        else
        {
            QCSER_DbgPrint
            (
                QCSER_DBG_MASK_CONTROL,
                QCSER_DBG_LEVEL_TRACE,
                ("<%ws> QCRD_ScanForWaitMask uart state unchanged\n", pDevContext->PortName)
            );
        }
    }
    else
    {
        QCSER_DbgPrint
        (
            QCSER_DBG_MASK_CONTROL,
            QCSER_DBG_LEVEL_TRACE,
            ("<%ws> QCRD_ScanForWaitMask skip scanning, rx ring buffer is empty\n", pDevContext->PortName)
        );
    }
}

/****************************************************************************
 *
 * function: QCRD_ReadRequestHandlerThread
 *
 * purpose:  Kernel thread that manages all read operations. Waits on
 *           multiple events to handle file open/close, device power
 *           transitions, URB completions, application read requests,
 *           read timeouts, and device removal.
 *
 * arguments:pContext = pointer to the device context.
 *
 * returns:  VOID (thread exits via PsTerminateSystemThread)
 *
 ****************************************************************************/
void QCRD_ReadRequestHandlerThread
(
    PVOID pContext
)
{
    NTSTATUS         status = STATUS_SUCCESS;
    WDFREQUEST       request, pendingTimeoutRequest = NULL;
    PREQUEST_CONTEXT pReqContext;
    PDEVICE_CONTEXT  pDevContext = pContext;
    ULONG            devErrCnt = 0;
    WDFIOTARGET      ioTarget = NULL;
    PKWAIT_BLOCK     pWaitBlock = NULL;
    BOOLEAN          bRunning = TRUE;
    BOOLEAN          bDeviceOpened = FALSE;
    BOOLEAN          bDeviceAwaken = FALSE;
    BOOLEAN          bBufferOverflow = FALSE;
    BOOLEAN          bDeviceGone = FALSE;
    PLIST_ENTRY      head;
    PLIST_ENTRY      peek;
    PREAD_BUFFER_PARAM pBufferParam;        // for read urbs
    WDF_REQUEST_PARAMETERS requestParam;    // for application requests
    PRING_BUFFER rxBuffer = &pDevContext->ReadRingBuffer;

    if (pDevContext->BulkIN == NULL)
    {
        QCSER_DbgPrint
        (
            QCSER_DBG_MASK_READ,
            QCSER_DBG_LEVEL_ERROR,
            ("<%ws> RIRP: QCRD_ReadRequestHandlerThread ERROR no USB pipe for read, exiting\n", pDevContext->PortName)
        );
        KeSetEvent(&pDevContext->ReadThreadStartedEvent, IO_NO_INCREMENT, FALSE);
        PsTerminateSystemThread(STATUS_SUCCESS);
        return;
    }

    ioTarget = WdfUsbTargetPipeGetIoTarget(pDevContext->BulkIN);
    pWaitBlock = ExAllocatePoolUninitialized(NonPagedPoolNx, (READ_THREAD_RESUME_EVENT_COUNT) * sizeof(KWAIT_BLOCK), '3gaT');

    if (pWaitBlock == NULL)
    {
        QCLOG_CRITICAL(pDevContext, QCSER_DBG_MASK_READ, "read thread wait block alloc FAILED, device FAILED");
        WdfDeviceSetFailed(pDevContext->Device, WdfDeviceFailedNoRestart);
        bRunning = FALSE;
    }
    else
    {
        KeClearEvent(&pDevContext->ReadThreadD0EntryReadyEvent);
        KeClearEvent(&pDevContext->ReadThreadD0ExitReadyEvent);
        KeSetEvent(&pDevContext->ReadThreadStartedEvent, IO_NO_INCREMENT, FALSE);
    }

    QCSER_DbgPrint
    (
        QCSER_DBG_MASK_CONTROL,
        QCSER_DBG_LEVEL_TRACE,
        ("<%ws> RIRP: QCRD_ReadRequestHandlerThread rx buffer capacity: %llu\n", pDevContext->PortName, QCUTIL_RingBufferBytesFree(rxBuffer))
    );

    while (bRunning)
    {
        QCSER_DbgPrint
        (
            QCSER_DBG_MASK_READ,
            QCSER_DBG_LEVEL_TRACE,
            ("<%ws> RIRP: QCRD_ReadRequestHandlerThread wait for event...\n", pDevContext->PortName)
        );
        status = KeWaitForMultipleObjects
        (
            READ_THREAD_RESUME_EVENT_COUNT,
            pDevContext->ReadThreadResumeEvents,
            WaitAny,
            Executive,
            KernelMode,
            FALSE,
            NULL,
            pWaitBlock
        );
        QCSER_DbgPrint
        (
            QCSER_DBG_MASK_READ,
            QCSER_DBG_LEVEL_TRACE,
            ("<%ws> RIRP: QCRD_ReadRequestHandlerThread wakeup from event... status: 0x%x\n", pDevContext->PortName, status)
        );
        if ((ULONG)status < READ_THREAD_RESUME_EVENT_COUNT)
        {
            QCLOG_RecordEvent(pDevContext, QCLOG_EV_RD_THREAD, NULL, STATUS_SUCCESS, (ULONG)status,
                              (ULONG)QCUTIL_RingBufferBytesUsed(rxBuffer), 0, 0);
        }
        switch (status)
        {
            case READ_THREAD_FILE_CLOSE_EVENT:
            {
                QCSER_DbgPrint
                (
                    QCSER_DBG_MASK_READ,
                    QCSER_DBG_LEVEL_TRACE,
                    ("<%ws> RIRP: QCRD_ReadRequestHandlerThread READ_THREAD_FILE_CLOSE_EVENT triggered\n", pDevContext->PortName)
                );
                KeClearEvent(&pDevContext->FileCloseEventRead);
                bDeviceOpened = FALSE;
                // reset urbs and put them into free list
                KeCancelTimer(&pDevContext->ReadTimer);
                WdfIoQueuePurgeSynchronously(pDevContext->TimeoutReadQueue);
                WdfIoTargetStop(ioTarget, WdfIoTargetCancelSentIo);
                QCRD_ClearBuffer(pDevContext);
                bDeviceGone = FALSE;
                devErrCnt = 0;
                KeSetEvent(&pDevContext->ReadThreadFileCloseReadyEvent, IO_NO_INCREMENT, FALSE);
                break;
            }
            case READ_THREAD_FILE_CREATE_EVENT:
            {
                QCSER_DbgPrint
                (
                    QCSER_DBG_MASK_READ,
                    QCSER_DBG_LEVEL_TRACE,
                    ("<%ws> RIRP: QCRD_ReadRequestHandlerThread READ_THREAD_FILE_CREATE_EVENT triggered\n", pDevContext->PortName)
                );
                KeClearEvent(&pDevContext->FileCreateEvent);
                bDeviceOpened = TRUE;
                WdfIoTargetStart(ioTarget);
                WdfIoQueueStart(pDevContext->TimeoutReadQueue);

                // send read urbs to device
#ifdef QCUSB_MUX_PROTOCOL
                if (pDevContext->DeviceFunction != QCUSB_DEV_FUNC_LPC && pDevContext->DeviceFunction != QCUSB_DEV_FUNC_VI)
#endif
                {
                    size_t sentCount = QCRD_SendReadUrbs(pDevContext, ioTarget);
                    QCSER_DbgPrint
                    (
                        QCSER_DBG_MASK_READ,
                        QCSER_DBG_LEVEL_TRACE,
                        ("<%ws> RIRP: QCRD_ReadRequestHandlerThread finish sending pre-read urbs count: %llu\n", pDevContext->PortName, sentCount)
                    );
                }
                break;
            }
            case READ_THREAD_CLEAR_BUFFER_EVENT:
            {
                QCSER_DbgPrint
                (
                    QCSER_DBG_MASK_READ,
                    QCSER_DBG_LEVEL_TRACE,
                    ("<%ws> RIRP: QCRD_ReadRequestHandlerThread READ_THREAD_CLEAR_BUFFER_EVENT triggered\n", pDevContext->PortName)
                );
                KeClearEvent(&pDevContext->ReadThreadClearBufferEvent);
                QCRD_ClearBuffer(pDevContext);
                QCRD_SendReadUrbs(pDevContext, ioTarget);
                KeSetEvent(&pDevContext->ReadPurgeCompletionEvent, IO_NO_INCREMENT, FALSE);
                break;
            }
            case READ_THREAD_SESSION_TOTAL_SET_EVENT:
            {
                QCSER_DbgPrint
                (
                    QCSER_DBG_MASK_READ,
                    QCSER_DBG_LEVEL_TRACE,
                    ("<%ws> RIRP: QCRD_ReadRequestHandlerThread READ_THREAD_SESSION_TOTAL_SET_EVENT triggered\n", pDevContext->PortName)
                );
                KeClearEvent(&pDevContext->SessionTotalSetEvent);
#ifdef QCUSB_MUX_PROTOCOL
                if (pDevContext->DeviceFunction == QCUSB_DEV_FUNC_LPC)
                {
                    QCRD_CleanupReadQueues(pDevContext);
                    QCSER_DbgPrint
                    (
                        QCSER_DBG_MASK_READ,
                        QCSER_DBG_LEVEL_TRACE,
                        ("<%ws> RIRP: QCRD_ReadRequestHandlerThread LPC device session total read value: %llu\n",
                        pDevContext->PortName, pDevContext->QcStats.SessionTotal)
                    );
                }
                else if (pDevContext->DeviceFunction == QCUSB_DEV_FUNC_VI)
                {
                    // cleanup outdated urbs
                    if (pDevContext->PendingReadRequest != NULL)
                    {
                        QCSER_DbgPrint
                        (
                            QCSER_DBG_MASK_READ,
                            QCSER_DBG_LEVEL_TRACE,
                            ("<%ws> RIRP: QCRD_ReadRequestHandlerThread LPC/VI clean up outdated urbs\n", pDevContext->PortName)
                        );
                        QCRD_CleanupReadQueues(pDevContext);
                        WdfRequestCompleteWithInformation(pDevContext->PendingReadRequest, STATUS_CANCELLED, 0);
                        pDevContext->PendingReadRequest = NULL;
                    }
                    pDevContext->QcStats.SessionTotal = 0;
                    status = WdfIoQueueRetrieveNextRequest(pDevContext->ReadQueue, &pDevContext->PendingReadRequest);
                    if (NT_SUCCESS(status) && pDevContext->PendingReadRequest != NULL)
                    {
                        // set sessionTotal and save pending request
                        WDF_REQUEST_PARAMETERS_INIT(&requestParam);
                        WdfRequestGetParameters(pDevContext->PendingReadRequest, &requestParam);
                        pDevContext->QcStats.SessionTotal = requestParam.Parameters.Read.Length;
                        QCSER_DbgPrint
                        (
                            QCSER_DBG_MASK_READ,
                            QCSER_DBG_LEVEL_TRACE,
                            ("<%ws> RIRP: QCRD_ReadRequestHandlerThread VI device session total set value: %llu, request: 0x%p\n",
                            pDevContext->PortName, pDevContext->QcStats.SessionTotal, pDevContext->PendingReadRequest)
                        );
                    }
                }

                // create and send read urbs
                size_t sessionTotal = (size_t)pDevContext->QcStats.SessionTotal;
                ULONGLONG readBufferSize = 0;
                ULONG index = 0;
                while (sessionTotal > 0)
                {
                    if (sessionTotal >= pDevContext->UrbReadBufferSize)
                    {
                        readBufferSize = pDevContext->UrbReadBufferSize;
                    }
                    else
                    {
                        readBufferSize = sessionTotal;
                    }
                    sessionTotal -= (size_t)readBufferSize;

                    QCSER_DbgPrint
                    (
                        QCSER_DBG_MASK_READ,
                        QCSER_DBG_LEVEL_TRACE,
                        ("<%ws> RIRP: QCRD_ReadRequestHandlerThread LPC/VI sending read urb index: [%lu], size: %llu\n", pDevContext->PortName, index, readBufferSize)
                    );

                    WDFREQUEST outRequest = NULL;
                    // create urb
                    if (!NT_SUCCESS(status = QCRD_CreateReadUrb(pDevContext, (size_t)readBufferSize, '4gaT', &outRequest)))
                    {
                        QCSER_DbgPrint
                        (
                            QCSER_DBG_MASK_READ,
                            QCSER_DBG_LEVEL_ERROR,
                            ("<%ws> RIRP: QCRD_ReadRequestHandlerThread LPC/VI urb create FAILED status: 0x%x\n", pDevContext->PortName, status)
                        );
                    }

                    // init urb
                    if (NT_SUCCESS(status))
                    {
                        if (!NT_SUCCESS(status = QCRD_ResetReadUrb(pDevContext, outRequest)))
                        {
                            QCSER_DbgPrint
                            (
                                QCSER_DBG_MASK_READ,
                                QCSER_DBG_LEVEL_ERROR,
                                ("<%ws> RIRP: QCRD_ReadRequestHandlerThread LPC/VI urb init FAILED status: 0x%x\n", pDevContext->PortName, status)
                            );
                        }
                    }

                    // send urb
                    if (NT_SUCCESS(status))
                    {
                        pReqContext = QCReqGetContext(outRequest);
                        QCUTIL_InsertTailList(&pDevContext->UrbReadPendingList, &pReqContext->Link, pDevContext->UrbReadListLock, &pDevContext->UrbReadPendingListLength);
                        if (!NT_SUCCESS(status = QCRD_SendReadUrb(pDevContext, outRequest, ioTarget)))
                        {
                            QCUTIL_RemoveEntryList(&pReqContext->Link, pDevContext->UrbReadListLock, &pDevContext->UrbReadPendingListLength);
                            QCSER_DbgPrint
                            (
                                QCSER_DBG_MASK_READ,
                                QCSER_DBG_LEVEL_ERROR,
                                ("<%ws> RIRP: QCRD_ReadRequestHandlerThread LPC/VI urb send FAILED status: 0x%x\n", pDevContext->PortName, status)
                            );
                        }
                    }

                    if (!NT_SUCCESS(status))
                    {
                        if (outRequest != NULL)
                        {
                            WdfObjectDelete(outRequest);
                            outRequest = NULL;
                        }
                        if (index > 0)
                        {
                            QCRD_CleanupReadQueues(pDevContext);
                        }
                        if (pDevContext->PendingReadRequest != NULL)
                        {
                            WdfRequestCompleteWithInformation(pDevContext->PendingReadRequest, status, 0);
                            pDevContext->PendingReadRequest = NULL;
                        }
                        pDevContext->UrbReadListCapacity = 0;
                        break;
                    }

                    QCSER_DbgPrint
                    (
                        QCSER_DBG_MASK_READ,
                        QCSER_DBG_LEVEL_TRACE,
                        ("<%ws> RIRP: QCRD_ReadRequestHandlerThread LPC/VI read urb sent 0x%p, size: %llu\n", pDevContext->PortName, outRequest, readBufferSize)
                    );

                    index++;
                    pDevContext->UrbReadListCapacity = index;
                }

                QCSER_DbgPrint
                (
                    QCSER_DBG_MASK_READ,
                    QCSER_DBG_LEVEL_TRACE,
                    ("<%ws> RIRP: QCRD_ReadRequestHandlerThread session total finish sending read urbs free list length: %llu, session total left: %llu\n",
                        pDevContext->PortName, pDevContext->UrbReadFreeListLength, sessionTotal)
                );
#endif
                break;
            }
            case READ_THREAD_REQUEST_COMPLETION_EVENT:
            {
                QCSER_DbgPrint
                (
                    QCSER_DBG_MASK_READ,
                    QCSER_DBG_LEVEL_TRACE,
                    ("<%ws> RIRP: QCRD_ReadRequestHandlerThread READ_THREAD_REQUEST_COMPLETION_EVENT triggered\n", pDevContext->PortName)
                );
                KeClearEvent(&pDevContext->ReadRequestCompletionEvent);

                head = &pDevContext->UrbReadCompletionList;
                WdfSpinLockAcquire(pDevContext->UrbReadListLock);
                while (!IsListEmpty(head))
                {
                    // retrieve an completed urb
                    peek = head->Flink;
                    pReqContext = CONTAINING_RECORD(peek, REQUEST_CONTEXT, Link);
                    pBufferParam = pReqContext->ReadBufferParam;
                    request = pReqContext->Self;

                    if (!NT_SUCCESS(status = WdfRequestGetStatus(request)) && (status != STATUS_CANCELLED))
                    {
                        devErrCnt++;
                        QCSER_DbgPrint
                        (
                            QCSER_DBG_MASK_READ,
                            QCSER_DBG_LEVEL_CRITICAL,
                            ("<%ws> RIRP: QCRD_ReadRequestHandlerThread device error count at completion: %lu, request: 0x%p, status: 0x%x\n",
                            pDevContext->PortName, devErrCnt, request, WdfRequestGetStatus(request))
                        );
                        if (devErrCnt == 1)
                        {
                            // first error of a burst only - avoids flooding the critical log
                            QCLOG_ERROR(pDevContext, QCSER_DBG_MASK_READ, "read URB failed status: 0x%x (first in burst)", status);
                            QCLOG_DumpHistory(pDevContext, "rx urb error", FALSE);
                        }
                        if (devErrCnt >= gVendorConfig.UrbReadErrorMaxLimit)
                        {
                            QCSER_DbgPrint
                            (
                                QCSER_DBG_MASK_READ,
                                QCSER_DBG_LEVEL_CRITICAL,
                                ("<%ws> RIRP: QCRD_ReadRequestHandlerThread device error exceeds limits: %lu, driver FAILED\n", pDevContext->PortName, devErrCnt)
                            );
                            QCLOG_CRITICAL(pDevContext, QCSER_DBG_MASK_READ, "read error count %lu at completion exceeds limit, device FAILED", devErrCnt);
                            QCLOG_DumpHistory(pDevContext, "rx error limit", TRUE);
                            WdfDeviceSetFailed(pDevContext->Device, WdfDeviceFailedNoRestart);
                            break;
                        }
                        /*
                         * STATUS_NO_SUCH_DEVICE means the device is gone before
                         * WdfIoTargetStop had a chance to cancel in-flight URBs
                         * (typical in UDE / surprise removal). Mark device gone so
                         * REQUEST_ARRIVE_EVENT does not re-dispatch URBs from the
                         * free list — that would create a ~40K/sec retry storm
                         * until D0Exit finally fires. The pipeline is restarted
                         * cleanly in D0_ENTRY_EVENT after re-enumeration.
                         */
                        if (WdfRequestGetStatus(request) == STATUS_NO_SUCH_DEVICE)
                        {
                            bDeviceGone = TRUE;
                        }
                    }
                    else
                    {
                        QCSER_DbgPrint
                        (
                            QCSER_DBG_MASK_READ,
                            QCSER_DBG_LEVEL_CRITICAL,
                            ("<%ws> RIRP: QCRD_ReadRequestHandlerThread reset device error count at completion\n", pDevContext->PortName)
                        );
                        devErrCnt = 0;
                    }

                    if (pBufferParam->AvailableBytes == 0)
                    {
                        // nothing is received
                        QCSER_DbgPrint
                        (
                            QCSER_DBG_MASK_READ,
                            QCSER_DBG_LEVEL_TRACE,
                            ("<%ws> RIRP: QCRD_ReadRequestHandlerThread received 0 bytes request: 0x%p, status: 0x%x\n",
                            pDevContext->PortName, request, WdfRequestGetStatus(request))
                        );
                        QCUTIL_RemoveEntryList(peek, NULL, &pDevContext->UrbReadCompletionListLength);
                        QCUTIL_InsertTailList(&pDevContext->UrbReadFreeList, peek, NULL, &pDevContext->UrbReadFreeListLength);
                    }
                    else if (pBufferParam->AvailableBytes > QCUTIL_RingBufferBytesFree(rxBuffer))
                    {
                        // no space to copy the data, the data will be kept inside the urb in completion list
                        QCSER_DbgPrint
                        (
                            QCSER_DBG_MASK_READ,
                            QCSER_DBG_LEVEL_TRACE,
                            ("<%ws> RIRP: QCRD_ReadRequestHandlerThread buffer is nearly full at stage 0, bytes needed: %llu, bytes available: %llu, \n",
                            pDevContext->PortName, pBufferParam->AvailableBytes, QCUTIL_RingBufferBytesFree(rxBuffer))
                        );
                        if (!bBufferOverflow)
                        {
                            InterlockedIncrement(&pDevContext->LogStats.RingOverflows);  // count each stall once
                            QCLOG_RecordEvent(pDevContext, QCLOG_EV_RING_STALL, request, STATUS_SUCCESS, (ULONG)pBufferParam->AvailableBytes,
                                              (ULONG)QCUTIL_RingBufferBytesFree(rxBuffer), 0, 0);
                        }
                        bBufferOverflow = TRUE;
                        break;
                    }
                    else
                    {
                        QCUTIL_RemoveEntryList(peek, NULL, &pDevContext->UrbReadCompletionListLength);
                        pDevContext->UrbReadCompletionListDataSize -= pBufferParam->AvailableBytes;
                        WdfSpinLockRelease(pDevContext->UrbReadListLock);

                        // copy data into rx buffer
                        status = QCUTIL_RingBufferWrite(rxBuffer, pBufferParam->pReadBuffer, pBufferParam->AvailableBytes);
                        if (!NT_SUCCESS(status))
                        {
                            QCSER_DbgPrint
                            (
                                QCSER_DBG_MASK_READ,
                                QCSER_DBG_LEVEL_CRITICAL,
                                ("<%ws> RIRP: QCRD_ReadRequestHandlerThread copy to ring buffer FAILED status: 0x%x, driver FAILED\n", pDevContext->PortName, status)
                            );
                            QCLOG_CRITICAL(pDevContext, QCSER_DBG_MASK_READ, "rx ring buffer copy FAILED status: 0x%x, device FAILED", status);
                            QCLOG_DumpHistory(pDevContext, "rx ring copy failure", TRUE);
                            QCUTIL_InsertTailList(&pDevContext->UrbReadFreeList, peek, NULL, &pDevContext->UrbReadFreeListLength);
                            WdfDeviceSetFailed(pDevContext->Device, WdfDeviceFailedNoRestart);
                            break;
                        }
                        else
                        {
                            // move the urb into free list to resend later
                            QCUTIL_InsertTailList(&pDevContext->UrbReadFreeList, peek, NULL, &pDevContext->UrbReadFreeListLength);
                            QCSER_DbgPrint
                            (
                                QCSER_DBG_MASK_READ,
                                QCSER_DBG_LEVEL_TRACE,
                                ("<%ws> RIRP: QCRD_ReadRequestHandlerThread copied %llu bytes into ring buffer, bytes used: %llu, bytes available: %llu\n",
                                pDevContext->PortName, pBufferParam->AvailableBytes, QCUTIL_RingBufferBytesUsed(rxBuffer), QCUTIL_RingBufferBytesFree(rxBuffer))
                            );
                        }
                        pDevContext->AmountInInQueue = QCUTIL_RingBufferBytesUsed(rxBuffer);
                        QCLOG_UpdatePeak(&pDevContext->LogStats.RingHighWater, pDevContext->AmountInInQueue);
                        QCSER_DbgPrint
                        (
                            QCSER_DBG_MASK_READ,
                            QCSER_DBG_LEVEL_TRACE,
                            ("<%ws> RIRP: QCRD_ReadRequestHandlerThread buffered %llu bytes into rx ring buffer, space used: %llu bytes, space free: %llu bytes\n",
                            pDevContext->PortName, pBufferParam->AvailableBytes, QCUTIL_RingBufferBytesUsed(rxBuffer), QCUTIL_RingBufferBytesFree(rxBuffer))
                        );
                        QCRD_ScanForWaitMask(pDevContext, pDevContext->Chars.EventChar, pDevContext->WaitMask);
                        WdfSpinLockAcquire(pDevContext->UrbReadListLock);
                    }
                }
                WdfSpinLockRelease(pDevContext->UrbReadListLock);

                if (pDevContext->DeviceFunction != QCUSB_DEV_FUNC_VI ||
                    QCUTIL_RingBufferBytesUsed(rxBuffer) >= pDevContext->QcStats.SessionTotal)
                {
                    KeSetEvent(&pDevContext->ReadRequestArriveEvent, IO_NO_INCREMENT, FALSE);
                }

                // QUD-1837: Re-arm ReadIntervalTimeout timer when new data arrives
                // and a request is pending in the timeout queue. This resets the
                // inter-byte gap timer so the request completes only after the
                // device stops sending data for ReadIntervalTimeout milliseconds.
                if (bDeviceAwaken &&
                    pDevContext->ReadTimeout.bUseReadInterval &&
                    !QCUTIL_IsIoQueueEmpty(pDevContext->TimeoutReadQueue) &&
                    pDevContext->Timeouts.ReadIntervalTimeout > 0)
                {
                    LARGE_INTEGER riTimeoutValue;
                    riTimeoutValue.QuadPart = -10000LL * (LONGLONG)pDevContext->Timeouts.ReadIntervalTimeout;
                    KeSetTimer(&pDevContext->ReadTimer, riTimeoutValue, &pDevContext->ReadTimeoutDpc);
                    QCSER_DbgPrint
                    (
                        QCSER_DBG_MASK_READ,
                        QCSER_DBG_LEVEL_DETAIL,
                        ("<%ws> RIRP: QCRD_ReadRequestHandlerThread re-armed ReadIntervalTimeout timer (%lu ms)\n",
                        pDevContext->PortName, pDevContext->Timeouts.ReadIntervalTimeout)
                    );
                }
                break;
            }
            case READ_THREAD_REQUEST_ARRIVE_EVENT:
            {
                QCSER_DbgPrint
                (
                    QCSER_DBG_MASK_READ,
                    QCSER_DBG_LEVEL_TRACE,
                    ("<%ws> RIRP: QCRD_ReadRequestHandlerThread READ_THREAD_REQUEST_ARRIVE_EVENT triggered\n", pDevContext->PortName)
                );
                KeClearEvent(&pDevContext->ReadRequestArriveEvent);
                if (bDeviceOpened && bDeviceAwaken)
                {
                    // QUD-1837: When ReadIntervalTimeout is configured (cases 9/10),
                    // do NOT drain the ring buffer into the pending request. The
                    // request must stay in TimeoutReadQueue and only complete when
                    // the inter-byte gap timer (ReadIntervalTimeout) expires.
                    // COMPLETION_EVENT keeps the timer re-armed while data streams in;
                    // REQUEST_TIMEOUT_EVENT delivers buffered data when the gap occurs.
                    //
                    // Exception: if data is already in the ring buffer
                    // when the IRP arrives, bypass the timer and deliver immediately.
                    // The inter-byte gap has already elapsed for buffered bytes; waiting
                    // for the timer would add one Windows clock tick (~16 ms) of latency
                    // per byte, serialising delivery and causing severe throughput loss.
                    BOOLEAN useReadInterval = (pDevContext->ReadTimeout.bUseReadInterval &&
                                               pDevContext->Timeouts.ReadIntervalTimeout > 0 &&
                                               pDevContext->Timeouts.ReadIntervalTimeout != MAXULONG);

                    // Continue the oldest interval read before serving ReadQueue.
                    if (useReadInterval &&
                        !QCUTIL_IsIoQueueEmpty(pDevContext->TimeoutReadQueue) &&
                        QCUTIL_RingBufferBytesUsed(rxBuffer) > 0)
                    {
                        status = WdfIoQueueRetrieveNextRequest(pDevContext->TimeoutReadQueue, &pendingTimeoutRequest);
                        if (NT_SUCCESS(status) && pendingTimeoutRequest != NULL)
                        {
                            PREQUEST_CONTEXT intervalContext = QCReqGetContext(pendingTimeoutRequest);
                            PUCHAR intervalBuffer = NULL;
                            size_t bytesCopied = 0;

                            WDF_REQUEST_PARAMETERS_INIT(&requestParam);
                            WdfRequestGetParameters(pendingTimeoutRequest, &requestParam);
                            status = WdfRequestRetrieveOutputBuffer
                            (
                                pendingTimeoutRequest,
                                requestParam.Parameters.Read.Length,
                                &intervalBuffer,
                                NULL
                            );
                            if (NT_SUCCESS(status))
                            {
                                status = QCUTIL_RingBufferRead
                                (
                                    rxBuffer,
                                    intervalBuffer + intervalContext->IntervalReadBytesCopied,
                                    requestParam.Parameters.Read.Length - intervalContext->IntervalReadBytesCopied,
                                    &bytesCopied
                                );
                                if (NT_SUCCESS(status))
                                {
                                    intervalContext->IntervalReadBytesCopied += bytesCopied;
                                    pDevContext->AmountInInQueue = QCUTIL_RingBufferBytesUsed(rxBuffer);

                                    if (intervalContext->IntervalReadBytesCopied == requestParam.Parameters.Read.Length)
                                    {
                                        KeCancelTimer(&pDevContext->ReadTimer);
                                        KeClearEvent(&pDevContext->ReadRequestTimeoutEvent);
                                        WdfRequestCompleteWithInformation
                                        (
                                            pendingTimeoutRequest,
                                            STATUS_SUCCESS,
                                            intervalContext->IntervalReadBytesCopied
                                        );
                                    }
                                    else
                                    {
                                        // Return to the head of the manual queue it came from.
                                        // ForwardToIoQueue cannot target the request's current queue.
                                        status = WdfRequestRequeue(pendingTimeoutRequest);
                                        if (!NT_SUCCESS(status))
                                        {
                                            KeCancelTimer(&pDevContext->ReadTimer);
                                            KeClearEvent(&pDevContext->ReadRequestTimeoutEvent);
                                            WdfRequestCompleteWithInformation
                                            (
                                                pendingTimeoutRequest,
                                                status,
                                                intervalContext->IntervalReadBytesCopied
                                            );
                                        }
                                    }
                                }
                                else
                                {
                                    KeCancelTimer(&pDevContext->ReadTimer);
                                    KeClearEvent(&pDevContext->ReadRequestTimeoutEvent);
                                    WdfRequestCompleteWithInformation
                                    (
                                        pendingTimeoutRequest,
                                        status,
                                        intervalContext->IntervalReadBytesCopied
                                    );
                                }
                            }
                            else
                            {
                                KeCancelTimer(&pDevContext->ReadTimer);
                                KeClearEvent(&pDevContext->ReadRequestTimeoutEvent);
                                WdfRequestComplete(pendingTimeoutRequest, status);
                            }
                            pendingTimeoutRequest = NULL;
                        }
                    }

                    if (useReadInterval && QCUTIL_RingBufferBytesUsed(rxBuffer) == 0)
                    {
                        // If a new request is sitting in ReadQueue, move it to
                        // TimeoutReadQueue and arm the RI timer so it waits for
                        // the inter-byte gap instead of completing immediately.
                        if (QCUTIL_IsIoQueueEmpty(pDevContext->TimeoutReadQueue))
                        {
                            status = WdfIoQueueRetrieveNextRequest(pDevContext->ReadQueue, &pendingTimeoutRequest);
                            if (NT_SUCCESS(status) && pendingTimeoutRequest != NULL)
                            {
                                QCReqGetContext(pendingTimeoutRequest)->IntervalReadBytesCopied = 0;
                                WDF_REQUEST_PARAMETERS_INIT(&requestParam);
                                WdfRequestGetParameters(pendingTimeoutRequest, &requestParam);
                                QCLOG_RecordEvent(pDevContext, QCLOG_EV_READ_QUEUED, pendingTimeoutRequest, STATUS_PENDING,
                                                  (ULONG)requestParam.Parameters.Read.Length, (ULONG)pDevContext->ReadTimeout.ucTimeoutType,
                                                  1, pDevContext->Timeouts.ReadIntervalTimeout);
                                status = WdfRequestForwardToIoQueue(pendingTimeoutRequest, pDevContext->TimeoutReadQueue);
                                if (!NT_SUCCESS(status))
                                {
                                    WdfRequestComplete(pendingTimeoutRequest, status);
                                    QCSER_DbgPrint
                                    (
                                        QCSER_DBG_MASK_READ,
                                        QCSER_DBG_LEVEL_ERROR,
                                        ("<%ws> RIRP: QCRD_ReadRequestHandlerThread RI forward to timeout queue FAILED request: 0x%p, status: 0x%x\n",
                                        pDevContext->PortName, pendingTimeoutRequest, status)
                                    );
                                }
                                else
                                {
                                    QCSER_DbgPrint
                                    (
                                        QCSER_DBG_MASK_READ,
                                        QCSER_DBG_LEVEL_DETAIL,
                                        ("<%ws> RIRP: QCRD_ReadRequestHandlerThread RI forwarded request to timeout queue: 0x%p\n",
                                        pDevContext->PortName, pendingTimeoutRequest)
                                    );
                                }
                                pendingTimeoutRequest = NULL;
                            }
                        }

                        // Arm / re-arm the ReadIntervalTimeout inter-byte gap timer
                        // ONLY if data has already arrived in the ring buffer. Per
                        // MSDN, ReadIntervalTimeout is an inter-byte gap timer and
                        // must not start counting until after the first byte arrives.
                        // If no data is buffered yet, ReadFile must block until
                        // data arrives; COMPLETION_EVENT will arm the timer on
                        // first data arrival.
                        if (!QCUTIL_IsIoQueueEmpty(pDevContext->TimeoutReadQueue) &&
                            QCUTIL_RingBufferBytesUsed(rxBuffer) > 0)
                        {
                            LARGE_INTEGER riTimeoutValue;
                            riTimeoutValue.QuadPart = -10000LL * (LONGLONG)pDevContext->Timeouts.ReadIntervalTimeout;
                            KeCancelTimer(&pDevContext->ReadTimer);
                            KeClearEvent(&pDevContext->ReadRequestTimeoutEvent);
                            KeSetTimer(&pDevContext->ReadTimer, riTimeoutValue, &pDevContext->ReadTimeoutDpc);
                            QCSER_DbgPrint
                            (
                                QCSER_DBG_MASK_READ,
                                QCSER_DBG_LEVEL_DETAIL,
                                ("<%ws> RIRP: QCRD_ReadRequestHandlerThread RI arm inter-byte timer (%lu ms), ring bytes: %llu\n",
                                pDevContext->PortName, pDevContext->Timeouts.ReadIntervalTimeout, QCUTIL_RingBufferBytesUsed(rxBuffer))
                            );
                        }

                        // Intentionally skip the ring-buffer drain loop; data
                        // will be delivered by REQUEST_TIMEOUT_EVENT when the
                        // inter-byte gap timer expires.
                    }
                    // serve the pending application requests
                    else if (QCUTIL_RingBufferBytesUsed(rxBuffer) == 0)
                    {
                        QCSER_DbgPrint
                        (
                            QCSER_DBG_MASK_READ,
                            QCSER_DBG_LEVEL_TRACE,
                            ("<%ws> RIRP: QCRD_ReadRequestHandlerThread NO DATA AVAILABLE\n", pDevContext->PortName)
                        );

                        // push request to timeout pending queue
                        if (QCUTIL_IsIoQueueEmpty(pDevContext->TimeoutReadQueue))
                        {
                            // get a new request from read queue
                            status = WdfIoQueueRetrieveNextRequest(pDevContext->ReadQueue, &pendingTimeoutRequest);
                            if (NT_SUCCESS(status) && pendingTimeoutRequest != NULL)
                            {
                                QCSER_DbgPrint
                                (
                                    QCSER_DBG_MASK_READ,
                                    QCSER_DBG_LEVEL_TRACE,
                                    ("<%ws> RIRP: QCRD_ReadRequestHandlerThread NO DATA AVAILABLE, start read timeout\n", pDevContext->PortName)
                                );
                                WDF_REQUEST_PARAMETERS_INIT(&requestParam);
                                WdfRequestGetParameters(pendingTimeoutRequest, &requestParam);
                                if (QCRD_StartReadTimeout(pDevContext, (ULONG)requestParam.Parameters.Read.Length) == FALSE)
                                {
                                    // timeout immediately
                                    QCLOG_RecordEvent(pDevContext, QCLOG_EV_READ_DONE, pendingTimeoutRequest, STATUS_SUCCESS, 0,
                                                      (ULONG)requestParam.Parameters.Read.Length, QCLOG_RD_PATH_NO_WAIT, 0);
                                    WdfRequestComplete(pendingTimeoutRequest, STATUS_SUCCESS);
                                    QCSER_DbgPrint
                                    (
                                        QCSER_DBG_MASK_READ,
                                        QCSER_DBG_LEVEL_TRACE,
                                        ("<%ws> RIRP: QCRD_ReadRequestHandlerThread immediately timeout request: 0x%p\n", pDevContext->PortName, pendingTimeoutRequest)
                                    );
                                }
                                else
                                {
                                    ULONG rdLen = (ULONG)requestParam.Parameters.Read.Length;
                                    UCHAR rdCase = pDevContext->ReadTimeout.ucTimeoutType;
                                    ULONG rdMs = pDevContext->Timeouts.ReadTotalTimeoutConstant;
                                    if ((rdCase == QCSER_READ_TIMEOUT_CASE_3) || (rdCase == QCSER_READ_TIMEOUT_CASE_8))
                                    {
                                        rdMs += pDevContext->Timeouts.ReadTotalTimeoutMultiplier * rdLen;
                                    }
                                    QCLOG_RecordEvent(pDevContext, QCLOG_EV_READ_QUEUED, pendingTimeoutRequest, STATUS_PENDING,
                                                      rdLen, (ULONG)rdCase, 0, rdMs);
                                    status = WdfRequestForwardToIoQueue(pendingTimeoutRequest, pDevContext->TimeoutReadQueue);
                                    if (!NT_SUCCESS(status))
                                    {
                                        WdfRequestComplete(pendingTimeoutRequest, status);
                                        QCSER_DbgPrint
                                        (
                                            QCSER_DBG_MASK_READ,
                                            QCSER_DBG_LEVEL_TRACE,
                                            ("<%ws> RIRP: QCRD_ReadRequestHandlerThread FAILED to forward to timeout read queue request: 0x%p, status: 0x%x\n", pDevContext->PortName, pendingTimeoutRequest, status)
                                        );
                                    }
                                    else
                                    {
                                        QCSER_DbgPrint
                                        (
                                            QCSER_DBG_MASK_READ,
                                            QCSER_DBG_LEVEL_TRACE,
                                            ("<%ws> RIRP: QCRD_ReadRequestHandlerThread forward to timeout queue request: 0x%p\n", pDevContext->PortName, pendingTimeoutRequest)
                                        );
                                    }
                                }
                                pendingTimeoutRequest = NULL;
                            }
                        }
                    }
                    else
                    {
                        // Preserve QUD-1837 semantics: if a request is already waiting
                        // in TimeoutReadQueue and there is no new ReadQueue request,
                        // keep waiting for REQUEST_TIMEOUT_EVENT instead of bypassing.
                        if (useReadInterval &&
                            !QCUTIL_IsIoQueueEmpty(pDevContext->TimeoutReadQueue) &&
                            QCUTIL_IsIoQueueEmpty(pDevContext->ReadQueue))
                        {
                            QCSER_DbgPrint
                            (
                                QCSER_DBG_MASK_READ,
                                QCSER_DBG_LEVEL_TRACE,
                                ("<%ws> RIRP: QCRD_ReadRequestHandlerThread RI pending timeout request; keep timer-based completion, ring bytes: %llu\n",
                                pDevContext->PortName, QCUTIL_RingBufferBytesUsed(rxBuffer))
                            );
                        }
                        else
                        {
                            // If useReadInterval is true but data is already buffered,
                            // cancel any pending inter-byte timer before draining.
                            // KeCancelTimer returns FALSE if the DPC is already queued;
                            // in that case ReadTimeoutDpc will fire after KeClearEvent and
                            // set ReadRequestTimeoutEvent again. READ_THREAD_REQUEST_TIMEOUT_EVENT
                            // will then find the ring buffer empty (drained below) and complete
                            // any pending TimeoutReadQueue request with STATUS_TIMEOUT / 0 bytes.
                            // This is correct RI semantics: the inter-byte gap elapsed and no
                            // data was available for that request (it was consumed by ReadQueue).
                            if (useReadInterval)
                            {
                                KeCancelTimer(&pDevContext->ReadTimer);
                                KeClearEvent(&pDevContext->ReadRequestTimeoutEvent);
                                QCSER_DbgPrint
                                (
                                    QCSER_DBG_MASK_READ,
                                    QCSER_DBG_LEVEL_TRACE,
                                    ("<%ws> RIRP: QCRD_ReadRequestHandlerThread RI bypass: ring has %llu bytes, delivering immediately\n",
                                    pDevContext->PortName, QCUTIL_RingBufferBytesUsed(rxBuffer))
                                );
                            }

                            // iterate through the ring buffer
                            while (QCUTIL_RingBufferBytesUsed(rxBuffer) > 0)
                            {
                                // get a pending request and its parameter
                                if (pDevContext->DeviceFunction == QCUSB_DEV_FUNC_VI)
                                {
                                    if (QCUTIL_RingBufferBytesUsed(rxBuffer) >= pDevContext->QcStats.SessionTotal)
                                    {
                                        request = pDevContext->PendingReadRequest;
                                        pDevContext->PendingReadRequest = NULL;
                                        status = STATUS_SUCCESS;
                                    }
                                    else
                                    {
                                        request = NULL;
                                    }
                                }
                                else
                                {
                                    if (useReadInterval)
                                    {
                                        // RI bypass: only serve from ReadQueue to preserve QUD-1837
                                        // inter-byte gap semantics. TimeoutReadQueue requests are
                                        // waiting for the RI timer to expire and must not be stolen.
                                        status = WdfIoQueueRetrieveNextRequest(pDevContext->ReadQueue, &request);
                                    }
                                    else
                                    {
                                        // Non-RI cases (Case 5/11, etc.): check TimeoutReadQueue first,
                                        // then ReadQueue. For these cases the timeout is a simple "wait
                                        // for data or N ms" — data should be served immediately when it
                                        // arrives, regardless of which queue holds the request.
                                        status = WdfIoQueueRetrieveNextRequest(pDevContext->TimeoutReadQueue, &request);
                                        if (NT_SUCCESS(status) && request != NULL)
                                        {
                                            // Found pending request in TimeoutReadQueue — cancel timer
                                            // since we are serving data now (timeout no longer needed).
                                            KeCancelTimer(&pDevContext->ReadTimer);
                                            KeClearEvent(&pDevContext->ReadRequestTimeoutEvent);
                                        }
                                        else
                                        {
                                            // No request in TimeoutReadQueue, try ReadQueue
                                            status = WdfIoQueueRetrieveNextRequest(pDevContext->ReadQueue, &request);
                                        }
                                    }
                                }

                                if (!NT_SUCCESS(status) || request == NULL)
                                {
                                    // no request in queue, or operation failed
                                    QCSER_DbgPrint
                                    (
                                        QCSER_DBG_MASK_READ,
                                        QCSER_DBG_LEVEL_INFO,
                                        ("<%ws> RIRP: QCRD_ReadRequestHandlerThread get pending request from read queue FAILED status: 0x%x\n", pDevContext->PortName, status)
                                    );
                                    break;
                                }

                                WDF_REQUEST_PARAMETERS_INIT(&requestParam);
                                WdfRequestGetParameters(request, &requestParam);
                                size_t availableLength = QCUTIL_RingBufferBytesUsed(rxBuffer);
                                size_t requestedLength = requestParam.Parameters.Read.Length;
                                QCSER_DbgPrint
                                (
                                    QCSER_DBG_MASK_READ,
                                    QCSER_DBG_LEVEL_DETAIL,
                                    ("<%ws> RIRP: QCRD_ReadRequestHandlerThread request: 0x%p, requestedLength: %llu, availableBytes: %llu\n", pDevContext->PortName, request, requestedLength, availableLength)
                                );

                                size_t bytesCopied = 0;
                                PUCHAR outputRxBuffer = NULL;
                                WdfRequestRetrieveOutputBuffer(request, requestedLength, &outputRxBuffer, NULL);
                                status = QCUTIL_RingBufferRead(rxBuffer, outputRxBuffer, requestedLength, &bytesCopied);
                                if (NT_SUCCESS(status))
                                {
                                    QCLOG_RecordEvent(pDevContext, QCLOG_EV_READ_DONE, request, STATUS_SUCCESS, (ULONG)bytesCopied,
                                                      (ULONG)requestedLength, QCLOG_RD_PATH_RING, (ULONG)QCUTIL_RingBufferBytesUsed(rxBuffer));
                                    WdfRequestCompleteWithInformation(request, STATUS_SUCCESS, bytesCopied);
                                    QCSER_DbgPrint
                                    (
                                        QCSER_DBG_MASK_READ,
                                        QCSER_DBG_LEVEL_DETAIL,
                                        ("<%ws> RIRP: QCRD_ReadRequestHandlerThread rx data copy successfully length: %llu\n", pDevContext->PortName, bytesCopied)
                                    );
                                    if (bBufferOverflow == TRUE)
                                    {
                                        bBufferOverflow = FALSE;
                                        KeSetEvent(&pDevContext->ReadRequestCompletionEvent, IO_NO_INCREMENT, FALSE);
                                        QCSER_DbgPrint
                                        (
                                            QCSER_DBG_MASK_READ,
                                            QCSER_DBG_LEVEL_ERROR,
                                            ("<%ws> RIRP: QCRD_ReadRequestHandlerThread notify data consumed\n", pDevContext->PortName)
                                        );
                                    }
                                }
                                else
                                {
                                    // operation failed, do nothing but complete the request with failed status
                                    QCLOG_RecordEvent(pDevContext, QCLOG_EV_READ_DONE, request, status, 0, (ULONG)requestedLength,
                                                      QCLOG_RD_PATH_RING, (ULONG)QCUTIL_RingBufferBytesUsed(rxBuffer));
                                    WdfRequestCompleteWithInformation(request, status, 0);
                                    QCSER_DbgPrint
                                    (
                                        QCSER_DBG_MASK_READ,
                                        QCSER_DBG_LEVEL_ERROR,
                                        ("<%ws> RIRP: QCRD_ReadRequestHandlerThread rx data copy FAILED status: 0x%x\n", pDevContext->PortName, status)
                                    );
                                }
                            pDevContext->AmountInInQueue = QCUTIL_RingBufferBytesUsed(rxBuffer);
                            }
                        }
                    }

                    if (pDevContext->DeviceFunction == QCUSB_DEV_FUNC_VI)
                    {
                        QCSER_DbgPrint
                        (
                            QCSER_DBG_MASK_READ,
                            QCSER_DBG_LEVEL_TRACE,
                            ("<%ws> RIRP: QCRD_ReadRequestHandlerThread Vi device skip resending free list\n", pDevContext->PortName)
                        );
                        QCRD_CleanupReadQueues(pDevContext);
                        break;
                    }

                    QCSER_DbgPrint
                    (
                        QCSER_DBG_MASK_READ,
                        QCSER_DBG_LEVEL_TRACE,
                        ("<%ws> RIRP: QCRD_ReadRequestHandlerThread start to process free list\n", pDevContext->PortName)
                    );

                    /*
                     * Do not re-dispatch URBs when the device is gone
                     * (STATUS_NO_SUCH_DEVICE seen during surprise removal).
                     * Re-dispatching would immediately re-fail each URB and
                     * create a ~40 000/sec retry storm until D0Exit fires.
                     * Leave URBs in the free list; D0_ENTRY_EVENT will
                     * restart the pipeline cleanly after re-enumeration.
                     */
                    if (bDeviceGone)
                    {
                        QCSER_DbgPrint
                        (
                            QCSER_DBG_MASK_READ,
                            QCSER_DBG_LEVEL_DETAIL,
                            ("<%ws> RIRP: QCRD_ReadRequestHandlerThread skip free list dispatch, device gone\n", pDevContext->PortName)
                        );
                        break;
                    }

                    head = &pDevContext->UrbReadFreeList;
                    while (!IsListEmpty(head))
                    {
                        peek = head->Flink;
                        QCUTIL_RemoveEntryList(peek, NULL, &pDevContext->UrbReadFreeListLength);
                        pReqContext = CONTAINING_RECORD(peek, REQUEST_CONTEXT, Link);
                        pBufferParam = pReqContext->ReadBufferParam;
                        request = pReqContext->Self;

                        if (QCUTIL_RingBufferBytesFree(rxBuffer) >= pBufferParam->Capacity)
                        {
                            QCRD_ResetReadUrb(pDevContext, request);
                            QCUTIL_InsertTailList(&pDevContext->UrbReadPendingList, peek, pDevContext->UrbReadListLock, &pDevContext->UrbReadPendingListLength);
                            if (!NT_SUCCESS(status = QCRD_SendReadUrb(pDevContext, request, ioTarget)))
                            {
                                QCUTIL_RemoveEntryList(peek, pDevContext->UrbReadListLock, &pDevContext->UrbReadPendingListLength);
                                QCUTIL_InsertTailList(&pDevContext->UrbReadFreeList, peek, NULL, &pDevContext->UrbReadFreeListLength);
                                QCSER_DbgPrint
                                (
                                    QCSER_DBG_MASK_READ,
                                    QCSER_DBG_LEVEL_ERROR,
                                    ("<%ws> RIRP: QCRD_ReadRequestHandlerThread resent failed request: 0x%p, status: 0x%x\n", pDevContext->PortName, request, status)
                                );

                                devErrCnt++;
                                QCLOG_RecordEvent(pDevContext, QCLOG_EV_URB_RESEND_ERR, request, status, devErrCnt, 0, 0, 0);
                                if (devErrCnt >= gVendorConfig.NumOfRetriesOnError)
                                {
                                    QCSER_DbgPrint
                                    (
                                        QCSER_DBG_MASK_READ,
                                        QCSER_DBG_LEVEL_CRITICAL,
                                        ("<%ws> RIRP: QCRD_ReadRequestHandlerThread device error exceeds limits: %lu, driver FAILED\n", pDevContext->PortName, devErrCnt)
                                    );
                                    QCLOG_CRITICAL(pDevContext, QCSER_DBG_MASK_READ, "read resend error count %lu exceeds limit, last status: 0x%x, device FAILED", devErrCnt, status);
                                    QCLOG_DumpHistory(pDevContext, "rx resend error limit", TRUE);
                                    WdfDeviceSetFailed(pDevContext->Device, WdfDeviceFailedNoRestart);
                                    break;
                                }
                                else if (devErrCnt % gVendorConfig.UrbReadErrorThreshold == 0)
                                {
                                    // wait 1ms to resend next
                                    QCSER_DbgPrint
                                    (
                                        QCSER_DBG_MASK_READ,
                                        QCSER_DBG_LEVEL_CRITICAL,
                                        ("<%ws> RIRP: QCRD_ReadRequestHandlerThread device error count at resend failure: %lu, request: 0x%p, status: 0x%x\n",
                                        pDevContext->PortName, devErrCnt, request, status)
                                    );
                                    QCMAIN_Wait(pDevContext, -(1 * 10 * 1000));
                                }
                            }
                            else
                            {
                                devErrCnt = 0;
                                QCSER_DbgPrint
                                (
                                    QCSER_DBG_MASK_READ,
                                    QCSER_DBG_LEVEL_TRACE,
                                    ("<%ws> RIRP: QCRD_ReadRequestHandlerThread resent successfully read request: 0x%p\n", pDevContext->PortName, request)
                                );
                            }
                        }
                        else
                        {
                            // no space for new data, put it back and wait for the next
                            QCUTIL_InsertTailList(&pDevContext->UrbReadFreeList, peek, NULL, &pDevContext->UrbReadFreeListLength);
                            break;
                        }
                    }

                    QCSER_DbgPrint
                    (
                        QCSER_DBG_MASK_READ,
                        QCSER_DBG_LEVEL_TRACE,
                        ("<%ws> RIRP: QCRD_ReadRequestHandlerThread completed processing free list\n", pDevContext->PortName)
                    );
                }
                break;
            }
            case READ_THREAD_DEVICE_REMOVE_EVENT:
            {
                QCSER_DbgPrint
                (
                    QCSER_DBG_MASK_READ,
                    QCSER_DBG_LEVEL_TRACE,
                    ("<%ws> RIRP: QCRD_ReadRequestHandlerThread READ_THREAD_DEVICE_REMOVE_EVENT triggered\n", pDevContext->PortName)
                );
                bRunning = FALSE;
                break;
            }
            case READ_THREAD_DEVICE_D0_EXIT_EVENT:
            {
                QCSER_DbgPrint
                (
                    QCSER_DBG_MASK_READ,
                    QCSER_DBG_LEVEL_TRACE,
                    ("<%ws> RIRP: QCRD_ReadRequestHandlerThread READ_THREAD_DEVICE_D0_EXIT_EVENT triggered\n", pDevContext->PortName)
                );
                KeClearEvent(&pDevContext->ReadThreadD0ExitEvent);
                bDeviceAwaken = FALSE;
                WdfIoTargetStop(ioTarget, WdfIoTargetCancelSentIo);
                /*
                 * Discard stale URB completions that arrived before D0Exit
                 * to prevent old AT responses from leaking into the ring buffer after
                 * re-enumeration and appearing as garbage messages.
                 */
                if ((pDevContext->LogPortOpen != 0) &&
                    ((QCUTIL_RingBufferBytesUsed(rxBuffer) + pDevContext->UrbReadCompletionListDataSize) > 0))
                {
                    // log only: unread RX data is discarded while the port is still open
                    QCLOG_ERROR(pDevContext, QCSER_DBG_MASK_READ, "D0Exit discarded %lu B of unread RX data, port open",
                                (ULONG)(QCUTIL_RingBufferBytesUsed(rxBuffer) + pDevContext->UrbReadCompletionListDataSize));
                }
                QCRD_ClearBuffer(pDevContext);
                KeClearEvent(&pDevContext->ReadRequestCompletionEvent);
                bBufferOverflow = FALSE;
                bDeviceGone = FALSE;
                devErrCnt = 0;
                KeSetEvent(&pDevContext->ReadThreadD0ExitReadyEvent, IO_NO_INCREMENT, FALSE);
                break;
            }
            case READ_THREAD_DEVICE_D0_ENTRY_EVENT:
            {
                QCSER_DbgPrint
                (
                    QCSER_DBG_MASK_READ,
                    QCSER_DBG_LEVEL_TRACE,
                    ("<%ws> RIRP: QCRD_ReadRequestHandlerThread READ_THREAD_DEVICE_D0_ENTRY_EVENT triggered\n", pDevContext->PortName)
                );
                KeClearEvent(&pDevContext->ReadThreadD0EntryEvent);
                bDeviceAwaken = TRUE;
                WdfIoTargetStart(ioTarget);
                if (bDeviceOpened)
                {
                    size_t sentCount = QCRD_SendReadUrbs(pDevContext, ioTarget);
                    QCSER_DbgPrint
                    (
                        QCSER_DBG_MASK_READ,
                        QCSER_DBG_LEVEL_TRACE,
                        ("<%ws> RIRP: QCRD_ReadRequestHandlerThread READ_THREAD_DEVICE_D0_ENTRY_EVENT resend read urb count: %llu\n", pDevContext->PortName, sentCount)
                    );
                }
                KeSetEvent(&pDevContext->ReadThreadD0EntryReadyEvent, IO_NO_INCREMENT, FALSE);
                KeSetEvent(&pDevContext->ReadRequestArriveEvent, IO_NO_INCREMENT, FALSE);
                break;
            }
            case READ_THREAD_REQUEST_TIMEOUT_EVENT:
            {
                KeClearEvent(&pDevContext->ReadRequestTimeoutEvent);
                KeCancelTimer(&pDevContext->ReadTimer);
                QCSER_DbgPrint
                (
                    QCSER_DBG_MASK_READ,
                    QCSER_DBG_LEVEL_TRACE,
                    ("<%ws> RIRP: QCRD_ReadRequestHandlerThread READ_THREAD_REQUEST_TIMEOUT_EVENT triggered\n", pDevContext->PortName)
                );

                // QUD-1837: When ReadIntervalTimeout fires, deliver whatever data
                // is available in the ring buffer as a partial read with STATUS_SUCCESS,
                // rather than completing with STATUS_TIMEOUT and 0 bytes.
                if (pDevContext->ReadTimeout.bUseReadInterval)
                {
                    WDFREQUEST timeoutRequest = NULL;
                    status = WdfIoQueueRetrieveNextRequest(pDevContext->TimeoutReadQueue, &timeoutRequest);
                    if (NT_SUCCESS(status) && timeoutRequest != NULL)
                    {
                        PREQUEST_CONTEXT intervalContext = QCReqGetContext(timeoutRequest);
                        if (intervalContext->IntervalReadBytesCopied > 0)
                        {
                            WdfRequestCompleteWithInformation
                            (
                                timeoutRequest,
                                STATUS_SUCCESS,
                                intervalContext->IntervalReadBytesCopied
                            );
                            break;
                        }

                        WDF_REQUEST_PARAMETERS riRequestParam;
                        WDF_REQUEST_PARAMETERS_INIT(&riRequestParam);
                        WdfRequestGetParameters(timeoutRequest, &riRequestParam);

                        size_t riAvailable = QCUTIL_RingBufferBytesUsed(rxBuffer);
                        size_t riRequested = riRequestParam.Parameters.Read.Length;
                        size_t riBytesCopied = 0;
                        PUCHAR riOutputBuffer = NULL;

                        WdfRequestRetrieveOutputBuffer(timeoutRequest, riRequested, &riOutputBuffer, NULL);
                        status = QCUTIL_RingBufferRead(rxBuffer, riOutputBuffer, riRequested, &riBytesCopied);
                        if (NT_SUCCESS(status) && riBytesCopied > 0)
                        {
                            QCLOG_RecordEvent(pDevContext, QCLOG_EV_READ_DONE, timeoutRequest, STATUS_SUCCESS, (ULONG)riBytesCopied,
                                              (ULONG)riRequested, QCLOG_RD_PATH_RI_TIMER, (ULONG)QCUTIL_RingBufferBytesUsed(rxBuffer));
                            WdfRequestCompleteWithInformation(timeoutRequest, STATUS_SUCCESS, riBytesCopied);
                            QCSER_DbgPrint
                            (
                                QCSER_DBG_MASK_READ,
                                QCSER_DBG_LEVEL_DETAIL,
                                ("<%ws> RIRP: QCRD_ReadRequestHandlerThread ReadIntervalTimeout partial read completed, bytes: %llu (requested: %llu, available: %llu)\n",
                                pDevContext->PortName, riBytesCopied, riRequested, riAvailable)
                            );
                        }
                        else
                        {
                            QCLOG_RecordEvent(pDevContext, QCLOG_EV_READ_DONE, timeoutRequest, STATUS_TIMEOUT, 0,
                                              (ULONG)riRequested, QCLOG_RD_PATH_RI_TIMER, (ULONG)QCUTIL_RingBufferBytesUsed(rxBuffer));
                            WdfRequestCompleteWithInformation(timeoutRequest, STATUS_TIMEOUT, 0);
                            QCSER_DbgPrint
                            (
                                QCSER_DBG_MASK_READ,
                                QCSER_DBG_LEVEL_ERROR,
                                ("<%ws> RIRP: QCRD_ReadRequestHandlerThread ReadIntervalTimeout ring buffer read FAILED status: 0x%x\n",
                                pDevContext->PortName, status)
                            );
                        }
                        pDevContext->AmountInInQueue = QCUTIL_RingBufferBytesUsed(rxBuffer);
                    }
                }
                else if (pDevContext->ReadTimeout.bReturnOnAnyChars &&
                         QCUTIL_RingBufferBytesUsed(rxBuffer) > 0)
                {
                    // Case 5/11 defensive path: data arrived but was not served by
                    // REQUEST_ARRIVE_EVENT (should not happen after the drain-loop fix,
                    // but guard against races). Drain the buffer instead of discarding.
                    WDFREQUEST timeoutRequest = NULL;
                    status = WdfIoQueueRetrieveNextRequest(pDevContext->TimeoutReadQueue, &timeoutRequest);
                    if (NT_SUCCESS(status) && timeoutRequest != NULL)
                    {
                        WDF_REQUEST_PARAMETERS toRequestParam;
                        WDF_REQUEST_PARAMETERS_INIT(&toRequestParam);
                        WdfRequestGetParameters(timeoutRequest, &toRequestParam);

                        size_t toRequested = toRequestParam.Parameters.Read.Length;
                        size_t toBytesCopied = 0;
                        PUCHAR toOutputBuffer = NULL;

                        WdfRequestRetrieveOutputBuffer(timeoutRequest, toRequested, &toOutputBuffer, NULL);
                        status = QCUTIL_RingBufferRead(rxBuffer, toOutputBuffer, toRequested, &toBytesCopied);
                        if (NT_SUCCESS(status) && toBytesCopied > 0)
                        {
                            QCLOG_RecordEvent(pDevContext, QCLOG_EV_READ_DONE, timeoutRequest, STATUS_SUCCESS, (ULONG)toBytesCopied,
                                              (ULONG)toRequested, QCLOG_RD_PATH_TIMEOUT, (ULONG)QCUTIL_RingBufferBytesUsed(rxBuffer));
                            WdfRequestCompleteWithInformation(timeoutRequest, STATUS_SUCCESS, toBytesCopied);
                            QCSER_DbgPrint
                            (
                                QCSER_DBG_MASK_READ,
                                QCSER_DBG_LEVEL_DETAIL,
                                ("<%ws> RIRP: QCRD_ReadRequestHandlerThread timeout bReturnOnAnyChars drain completed, bytes: %llu\n",
                                pDevContext->PortName, toBytesCopied)
                            );
                        }
                        else
                        {
                            QCLOG_RecordEvent(pDevContext, QCLOG_EV_READ_DONE, timeoutRequest, STATUS_TIMEOUT, 0,
                                              (ULONG)toRequested, QCLOG_RD_PATH_TIMEOUT, 0);
                            WdfRequestCompleteWithInformation(timeoutRequest, STATUS_TIMEOUT, 0);
                        }
                        pDevContext->AmountInInQueue = QCUTIL_RingBufferBytesUsed(rxBuffer);
                    }
                    else
                    {
                        if (!QCUTIL_IsIoQueueEmpty(pDevContext->TimeoutReadQueue))
                        {
                            QCLOG_RecordEvent(pDevContext, QCLOG_EV_READ_DONE, NULL, STATUS_TIMEOUT, 0, 0,
                                              QCLOG_RD_PATH_TIMEOUT, (ULONG)QCUTIL_RingBufferBytesUsed(rxBuffer));
                        }
                        QCUTIL_IoQueuePopAndComplete(pDevContext->TimeoutReadQueue, STATUS_TIMEOUT, 0);
                    }
                }
                else
                {
                    // plain total/constant timeout with no data: the common "no response" case
                    if (!QCUTIL_IsIoQueueEmpty(pDevContext->TimeoutReadQueue))
                    {
                        QCLOG_RecordEvent(pDevContext, QCLOG_EV_READ_DONE, NULL, STATUS_TIMEOUT, 0, 0,
                                          QCLOG_RD_PATH_TIMEOUT, (ULONG)QCUTIL_RingBufferBytesUsed(rxBuffer));
                    }
                    else
                    {
                        // log only: the waiting read is already gone (typically cancelled by the app)
                        QCLOG_RecordEvent(pDevContext, QCLOG_EV_RD_NO_PENDING, NULL, STATUS_SUCCESS, 0,
                                          (ULONG)QCUTIL_RingBufferBytesUsed(rxBuffer), 0, 0);
                    }
                    QCUTIL_IoQueuePopAndComplete(pDevContext->TimeoutReadQueue, STATUS_TIMEOUT, 0);
                }
                break;
            }
            case READ_THREAD_SCAN_WAIT_MASK_EVENT:
            {
                QCSER_DbgPrint
                (
                    QCSER_DBG_MASK_READ,
                    QCSER_DBG_LEVEL_TRACE,
                    ("<%ws> RIRP: QCRD_ReadRequestHandlerThread READ_THREAD_SCAN_WAIT_MASK_EVENT triggered bDeviceOpened: %d, bDeviceAwaken: %d\n",
                    pDevContext->PortName, bDeviceOpened, bDeviceAwaken)
                );
                KeClearEvent(&pDevContext->ReadThreadScanWaitMaskEvent);
                if (bDeviceOpened)
                {
                    QCRD_ScanForWaitMask(pDevContext, pDevContext->Chars.EventChar, pDevContext->WaitMask);
                }
                break;
            }
            default:
            {
                QCSER_DbgPrint
                (
                    QCSER_DBG_MASK_READ,
                    QCSER_DBG_LEVEL_TRACE,
                    ("<%ws> RIRP: QCRD_ReadRequestHandlerThread wait for resume event status: 0x%x\n", pDevContext->PortName, status)
                );
                break;
            }
        }
    }

exit:
    QCSER_DbgPrint
    (
        QCSER_DBG_MASK_CONTROL,
        QCSER_DBG_LEVEL_TRACE,
        ("<%ws> RIRP: QCRD_ReadRequestHandlerThread exited status: 0x%x\n", pDevContext->PortName, status)
    );
    if (pWaitBlock != NULL)
    {
        ExFreePoolWithTag(pWaitBlock, '3gaT');
        pWaitBlock = NULL;
    }
    WdfIoQueuePurgeSynchronously(pDevContext->ReadQueue);
    KeSetEvent(&pDevContext->ReadThreadD0EntryReadyEvent, IO_NO_INCREMENT, FALSE);
    KeSetEvent(&pDevContext->ReadThreadD0ExitReadyEvent, IO_NO_INCREMENT, FALSE);
    PsTerminateSystemThread(status);
}

/****************************************************************************
 *
 * function: QCRD_CreateReadUrb
 *
 * purpose:  Allocates and initializes a new WDF read request (URB) with
 *           an associated data buffer and READ_BUFFER_PARAM structure for
 *           use on the bulk-IN pipe.
 *
 * arguments:pDevContext        = pointer to the device context.
 *           urbBufferSize      = size in bytes of the read data buffer.
 *           readBufferParamTag = pool tag for the READ_BUFFER_PARAM allocation.
 *           outRequest         = receives the newly created WDFREQUEST handle.
 *
 * returns:  NTSTATUS
 *
 ****************************************************************************/
NTSTATUS QCRD_CreateReadUrb
(
    PDEVICE_CONTEXT pDevContext,
    size_t          urbBufferSize,
    ULONG           readBufferParamTag,
    WDFREQUEST *outRequest
)
{
    NTSTATUS              status;
    WDFREQUEST            request;
    PVOID                 outputBuffer;
    WDFMEMORY             outputMemory;
    PREQUEST_CONTEXT      pReqContext;
    WDFIOTARGET           ioTarget = WdfUsbTargetPipeGetIoTarget(pDevContext->BulkIN);
    WDF_OBJECT_ATTRIBUTES requestAttr;
    WDF_OBJECT_ATTRIBUTES memoryAttr;
    WDF_OBJECT_ATTRIBUTES_INIT_CONTEXT_TYPE(&requestAttr, REQUEST_CONTEXT);
    WDF_OBJECT_ATTRIBUTES_INIT(&memoryAttr);

    QCSER_DbgPrint
    (
        QCSER_DBG_MASK_READ,
        QCSER_DBG_LEVEL_TRACE,
        ("<%ws> RIRP: QCRD_CreateReadUrb size: %llu\n", pDevContext->PortName, urbBufferSize)
    );

    requestAttr.ParentObject = pDevContext->UsbDevice;
    status = WdfRequestCreate
    (
        &requestAttr,
        ioTarget,
        &request
    );
    if (!NT_SUCCESS(status))
    {
        QCSER_DbgPrint
        (
            QCSER_DBG_MASK_READ,
            QCSER_DBG_LEVEL_ERROR,
            ("<%ws> RIRP: QCRD_CreateReadUrb urb create FAILED status: 0x%x\n", pDevContext->PortName, status)
        );
        goto exit;
    }

    QCSER_DbgPrint
    (
        QCSER_DBG_MASK_READ,
        QCSER_DBG_LEVEL_TRACE,
        ("<%ws> RIRP: QCRD_CreateReadUrb urb created request: 0x%p, status: 0x%x\n", pDevContext->PortName, request, status)
    );

    if (urbBufferSize > 0)
    {
        memoryAttr.ParentObject = request;
        status = WdfMemoryCreate
        (
            &memoryAttr,
            NonPagedPoolNx,
            0,
            urbBufferSize,
            &outputMemory,
            &outputBuffer
        );
        if (!NT_SUCCESS(status))
        {
            QCSER_DbgPrint
            (
                QCSER_DBG_MASK_READ,
                QCSER_DBG_LEVEL_ERROR,
                ("<%ws> RIRP: QCRD_CreateReadUrb urb memory allocate FAILED status: 0x%x\n", pDevContext->PortName, status)
            );
            WdfObjectDelete(request);
            goto exit;
        }
        RtlZeroMemory(outputBuffer, urbBufferSize);
        QCSER_DbgPrint
        (
            QCSER_DBG_MASK_READ,
            QCSER_DBG_LEVEL_TRACE,
            ("<%ws> RIRP: QCRD_CreateReadUrb urb memory created status: 0x%x, length: %llu\n", pDevContext->PortName, status, urbBufferSize)
        );
    }
    else
    {
        outputBuffer = NULL;
        outputMemory = NULL;
    }

    pReqContext = QCReqGetContext(request);
    pReqContext->Self = request;
    pReqContext->ReadBufferParam = ExAllocatePoolZero(NonPagedPoolNx, sizeof(READ_BUFFER_PARAM), readBufferParamTag);
    if (pReqContext->ReadBufferParam == NULL)
    {
        QCSER_DbgPrint
        (
            QCSER_DBG_MASK_READ,
            QCSER_DBG_LEVEL_ERROR,
            ("<%ws> RIRP: QCRD_CreateReadUrb allocate memory for ReadBufferParam FAILED\n", pDevContext->PortName)
        );
        WdfObjectDelete(request);
        status = STATUS_INSUFFICIENT_RESOURCES;
        goto exit;
    }

    pReqContext->ReadBufferParam->Capacity = urbBufferSize;
    pReqContext->ReadBufferParam->pReadMemory = outputMemory;

exit:
    if (NT_SUCCESS(status) && outRequest != NULL)
    {
        *outRequest = request;
    }
    return status;
}

/****************************************************************************
 *
 * function: QCRD_ResetReadUrb
 *
 * purpose:  Reuses an existing WDF read request by resetting its buffer
 *           parameters, re-registering the completion routine, and
 *           reformatting it for a bulk-IN pipe read.
 *
 * arguments:pDevContext = pointer to the device context.
 *           request     = the WDFREQUEST to reset and reformat.
 *
 * returns:  NTSTATUS
 *
 ****************************************************************************/
NTSTATUS QCRD_ResetReadUrb
(
    PDEVICE_CONTEXT pDevContext,
    WDFREQUEST      request
)
{
    NTSTATUS status;
    PREAD_BUFFER_PARAM pBufferParam;
    WDF_REQUEST_REUSE_PARAMS reuseParam;
    PREQUEST_CONTEXT pReqContext = QCReqGetContext(request);

    QCSER_DbgPrint
    (
        QCSER_DBG_MASK_READ,
        QCSER_DBG_LEVEL_TRACE,
        ("<%ws> RIRP: QCRD_ResetReadUrb request: 0x%p\n", pDevContext->PortName, request)
    );

    pBufferParam = pReqContext->ReadBufferParam;
    if (request == NULL || pBufferParam == NULL)
    {
        QCSER_DbgPrint
        (
            QCSER_DBG_MASK_READ,
            QCSER_DBG_LEVEL_ERROR,
            ("<%ws> RIRP: QCRD_ResetReadUrb FAILED pBufferParam: 0x%p\n", pDevContext->PortName, pBufferParam)
        );
        return STATUS_INVALID_PARAMETER;
    }

    // reset buffer parameters
    pBufferParam->pReadBuffer = WdfMemoryGetBuffer(pBufferParam->pReadMemory, NULL);
    pBufferParam->AvailableBytes = 0;

    // reuse request object
    WDF_REQUEST_REUSE_PARAMS_INIT(&reuseParam, WDF_REQUEST_REUSE_NO_FLAGS, STATUS_SUCCESS);
    status = WdfRequestReuse(request, &reuseParam);
    if (NT_SUCCESS(status))
    {
        WdfRequestSetCompletionRoutine(request, QCRD_EvtIoReadCompletionAsync, pDevContext);
        status = WdfUsbTargetPipeFormatRequestForRead
        (
            pDevContext->BulkIN,
            request,
            pBufferParam->pReadMemory,
            0
        );
        if (!NT_SUCCESS(status))
        {
            QCSER_DbgPrint
            (
                QCSER_DBG_MASK_READ,
                QCSER_DBG_LEVEL_ERROR,
                ("<%ws> RIRP: QCRD_ResetReadUrb request format FAILED status: 0x%x\n", pDevContext->PortName, status)
            );
        }
    }
    else
    {
        QCSER_DbgPrint
        (
            QCSER_DBG_MASK_READ,
            QCSER_DBG_LEVEL_ERROR,
            ("<%ws> RIRP: QCRD_ResetReadUrb request reuse FAILED status: 0x%x\n", pDevContext->PortName, status)
        );
    }
    return status;
}

/****************************************************************************
 *
 * function: QCRD_SendReadUrb
 *
 * purpose:  Sends a single pre-formatted read URB to the specified I/O
 *           target (bulk-IN pipe) asynchronously.
 *
 * arguments:pDevContext = pointer to the device context.
 *           request     = the WDFREQUEST to send.
 *           ioTarget    = the WDF I/O target for the bulk-IN pipe.
 *
 * returns:  NTSTATUS
 *
 ****************************************************************************/
NTSTATUS QCRD_SendReadUrb
(
    PDEVICE_CONTEXT pDevContext,
    WDFREQUEST      request,
    WDFIOTARGET     ioTarget
)
{
    QCSER_DbgPrint
    (
        QCSER_DBG_MASK_READ,
        QCSER_DBG_LEVEL_TRACE,
        ("<%ws> RIRP: QCRD_SendReadUrb request: 0x%p\n", pDevContext->PortName, request)
    );

    if (request == NULL || ioTarget == NULL)
    {
        return STATUS_INVALID_PARAMETER;
    }

    if (WdfRequestSend(request, ioTarget, WDF_NO_SEND_OPTIONS) == FALSE)
    {
        NTSTATUS status = WdfRequestGetStatus(request);
        QCSER_DbgPrint
        (
            QCSER_DBG_MASK_READ,
            QCSER_DBG_LEVEL_ERROR,
            ("<%ws> RIRP: QCRD_SendReadUrb read resend FAILED request: 0x%p, status: 0x%x\n", pDevContext->PortName, request, status)
        );
        return status;
    }
    else
    {
        QCSER_DbgPrint
        (
            QCSER_DBG_MASK_READ,
            QCSER_DBG_LEVEL_TRACE,
            ("<%ws> RIRP: QCRD_SendReadUrb read resent request: 0x%p\n", pDevContext->PortName, request)
        );
        return STATUS_SUCCESS;
    }
}

/****************************************************************************
 *
 * function: QCRD_SendReadUrbs
 *
 * purpose:  Iterates through the URB free list, resets each URB, and
 *           sends all available read URBs to the bulk-IN pipe I/O target.
 *
 * arguments:pDevContext = pointer to the device context.
 *           ioTarget    = the WDF I/O target for the bulk-IN pipe.
 *
 * returns:  SIZE_T - number of URBs successfully sent.
 *
 ****************************************************************************/
SIZE_T QCRD_SendReadUrbs
(
    PDEVICE_CONTEXT pDevContext,
    WDFIOTARGET     ioTarget
)
{
    size_t           sentCount = 0, queueCount = pDevContext->UrbReadFreeListLength;
    size_t           attempted = queueCount;
    PLIST_ENTRY      head = &pDevContext->UrbReadFreeList;
    PLIST_ENTRY      peek;
    WDFREQUEST       request;
    PREQUEST_CONTEXT pReqContext;
    NTSTATUS         status;

    QCSER_DbgPrint
    (
        QCSER_DBG_MASK_READ,
        QCSER_DBG_LEVEL_TRACE,
        ("<%ws> RIRP: QCRD_SendReadUrbs count: %llu\n", pDevContext->PortName, queueCount)
    );

    while (queueCount > 0)
    {
        peek = head->Flink;
        QCUTIL_RemoveEntryList(peek, NULL, &pDevContext->UrbReadFreeListLength);
        pReqContext = CONTAINING_RECORD(peek, REQUEST_CONTEXT, Link);
        request = pReqContext->Self;
        status = QCRD_ResetReadUrb(pDevContext, request);
        if (!NT_SUCCESS(status))
        {
            // failed to reset request
            QCSER_DbgPrint
            (
                QCSER_DBG_MASK_READ,
                QCSER_DBG_LEVEL_ERROR,
                ("<%ws> RIRP: QCRD_SendReadUrbs request reset FAILED request: 0x%p, status: 0x%x\n", pDevContext->PortName, request, status)
            );
            QCUTIL_InsertTailList(&pDevContext->UrbReadFreeList, peek, NULL, &pDevContext->UrbReadFreeListLength);
        }
        else
        {
            QCUTIL_InsertTailList(&pDevContext->UrbReadPendingList, peek, pDevContext->UrbReadListLock, &pDevContext->UrbReadPendingListLength);
            if (WdfRequestSend(request, ioTarget, WDF_NO_SEND_OPTIONS) == FALSE)
            {
                // failed to resend request
                status = WdfRequestGetStatus(request);
                QCSER_DbgPrint
                (
                    QCSER_DBG_MASK_READ,
                    QCSER_DBG_LEVEL_ERROR,
                    ("<%ws> RIRP: QCRD_SendReadUrbs read resend FAILED request: 0x%p, status: 0x%x\n", pDevContext->PortName, request, status)
                );
                QCUTIL_RemoveEntryList(peek, pDevContext->UrbReadListLock, &pDevContext->UrbReadPendingListLength);
                QCUTIL_InsertTailList(&pDevContext->UrbReadFreeList, peek, NULL, &pDevContext->UrbReadFreeListLength);
            }
            else
            {
                QCSER_DbgPrint
                (
                    QCSER_DBG_MASK_READ,
                    QCSER_DBG_LEVEL_TRACE,
                    ("<%ws> RIRP: QCRD_SendReadUrbs read request resend successfully request: 0x%p\n", pDevContext->PortName, request)
                );
                sentCount++;
            }
        }
        queueCount--;
    }

    QCLOG_RecordEvent(pDevContext, QCLOG_EV_URB_SENT, NULL, STATUS_SUCCESS, (ULONG)sentCount, (ULONG)attempted, 0, 0);
    return sentCount;
}

/****************************************************************************
 *
 * function: QCRD_CleanupReadQueues
 *
 * purpose:  Cancels all pending read URBs, purges the timeout read queue,
 *           moves completion-list entries to the free list, and deletes
 *           all URB objects to fully tear down the read pipeline.
 *
 * arguments:pDevContext = pointer to the device context.
 *
 * returns:  VOID
 *
 ****************************************************************************/
VOID QCRD_CleanupReadQueues
(
    PDEVICE_CONTEXT pDevContext
)
{
    PLIST_ENTRY      head;
    PLIST_ENTRY      peek;
    WDFREQUEST       request;
    PREQUEST_CONTEXT pReqContext = NULL;
    WDFIOTARGET      ioTarget = WdfUsbTargetPipeGetIoTarget(pDevContext->BulkIN);

    QCSER_DbgPrint
    (
        QCSER_DBG_MASK_READ,
        QCSER_DBG_LEVEL_TRACE,
        ("<%ws> RIRP: QCRD_CleanupReadQueues\n", pDevContext->PortName)
    );

    // purge timeout read queue
    KeCancelTimer(&pDevContext->ReadTimer);
    WdfIoQueuePurgeSynchronously(pDevContext->TimeoutReadQueue);

    // purge the bulk in pipe
    WdfIoTargetStop(ioTarget, WdfIoTargetCancelSentIo);
    QCSER_DbgPrint
    (
        QCSER_DBG_MASK_READ,
        QCSER_DBG_LEVEL_DETAIL,
        ("<%ws> RIRP: QCRD_CleanupReadQueues finished cancelling pending list, completion list: %llu, pending list: %llu, free list: %llu\n",
        pDevContext->PortName, pDevContext->UrbReadCompletionListLength, pDevContext->UrbReadPendingListLength, pDevContext->UrbReadFreeListLength)
    );

    // all urbs are cancelled, move them from completion queue to free queue
    QCRD_ClearBuffer(pDevContext);
    QCSER_DbgPrint
    (
        QCSER_DBG_MASK_READ,
        QCSER_DBG_LEVEL_DETAIL,
        ("<%ws> RIRP: QCRD_CleanupReadQueues finished cleaning up completion list, completion list: %llu, pending list: %llu, free list: %llu\n",
        pDevContext->PortName, pDevContext->UrbReadCompletionListLength, pDevContext->UrbReadPendingListLength, pDevContext->UrbReadFreeListLength)
    );

    // delete all urbs
    head = &pDevContext->UrbReadFreeList;
    while (!IsListEmpty(head))
    {
        peek = head->Flink;
        QCUTIL_RemoveEntryList(peek, NULL, &pDevContext->UrbReadFreeListLength);
        pReqContext = CONTAINING_RECORD(peek, REQUEST_CONTEXT, Link);
        request = pReqContext->Self;
        if (pReqContext->ReadBufferParam != NULL)
        {
            ExFreePoolWithTag(pReqContext->ReadBufferParam, '4gaT');
            pReqContext->ReadBufferParam = NULL;
        }
        WdfObjectDelete(request);
        QCSER_DbgPrint
        (
            QCSER_DBG_MASK_READ,
            QCSER_DBG_LEVEL_DETAIL,
            ("<%ws> RIRP: QCRD_CleanupReadQueues successfully deleted free list request 0x%p, len: %llu\n", pDevContext->PortName, request, pDevContext->UrbReadFreeListLength)
        );
    }
    QCSER_DbgPrint
    (
        QCSER_DBG_MASK_READ,
        QCSER_DBG_LEVEL_DETAIL,
        ("<%ws> RIRP: QCRD_CleanupReadQueues finished cleaning up free list, free list: %llu\n", pDevContext->PortName, pDevContext->UrbReadFreeListLength)
    );
}

/****************************************************************************
 *
 * function: QCRD_ClearBuffer
 *
 * purpose:  Clears the receive ring buffer and moves all entries from the
 *           URB completion list back to the free list, discarding any
 *           buffered but unread data.
 *
 * arguments:pDevContext = pointer to the device context.
 *
 * returns:  VOID
 *
 ****************************************************************************/
VOID QCRD_ClearBuffer
(
    PDEVICE_CONTEXT pDevContext
)
{
    PLIST_ENTRY      head;
    PLIST_ENTRY      peek;
    PREQUEST_CONTEXT pReqContext = NULL;
    WDFIOTARGET      ioTarget = WdfUsbTargetPipeGetIoTarget(pDevContext->BulkIN);

    QCSER_DbgPrint
    (
        QCSER_DBG_MASK_READ,
        QCSER_DBG_LEVEL_TRACE,
        ("<%ws> RIRP: QCRD_ClearBuffer\n", pDevContext->PortName)
    );

    QCUTIL_RingBufferClear(&pDevContext->ReadRingBuffer);
    pDevContext->AmountInInQueue = QCUTIL_RingBufferBytesUsed(&pDevContext->ReadRingBuffer);

    head = &pDevContext->UrbReadCompletionList;
    WdfSpinLockAcquire(pDevContext->UrbReadListLock);
    while (!IsListEmpty(head))
    {
        peek = head->Flink;
        QCUTIL_RemoveEntryList(peek, NULL, &pDevContext->UrbReadCompletionListLength);
        pReqContext = CONTAINING_RECORD(peek, REQUEST_CONTEXT, Link);
        if (pReqContext->ReadBufferParam != NULL)
        {
            pDevContext->UrbReadCompletionListDataSize -= pReqContext->ReadBufferParam->AvailableBytes;
        }
        QCUTIL_InsertTailList(&pDevContext->UrbReadFreeList, peek, NULL, &pDevContext->UrbReadFreeListLength);
    }
    WdfSpinLockRelease(pDevContext->UrbReadListLock);

    QCSER_DbgPrint
    (
        QCSER_DBG_MASK_READ,
        QCSER_DBG_LEVEL_DETAIL,
        ("<%ws> RIRP: QCRD_ClearBuffer finished clearing completion list, completion list len: %llu\n", pDevContext->PortName, pDevContext->UrbReadCompletionListLength)
    );
}

/****************************************************************************
 *
 * function: QCRD_StartReadTimeout
 *
 * purpose:  Evaluates the current read timeout configuration and, if a
 *           non-zero timeout applies, arms the read timer. Returns FALSE
 *           if the request should complete immediately with no data.
 *
 * arguments:pDevContext = pointer to the device context.
 *           readLength  = number of bytes requested by the read operation.
 *
 * returns:  BOOLEAN - TRUE if a timer was started, FALSE if the request
 *           should time out immediately.
 *
 ****************************************************************************/
BOOLEAN QCRD_StartReadTimeout
(
    PDEVICE_CONTEXT pDevContext,
    ULONG readLength
)
{
    LONGLONG timeoutMillisecond;

    QCSER_DbgPrint
    (
        QCSER_DBG_MASK_READ,
        QCSER_DBG_LEVEL_DETAIL,
        ("<%ws> RIRP: QCRD_StartReadTimeout read length: %lu, timeout type: %u, rc: %lu, rm: %lu\n",
        pDevContext->PortName, readLength, pDevContext->ReadTimeout.ucTimeoutType,
        pDevContext->Timeouts.ReadTotalTimeoutConstant, pDevContext->Timeouts.ReadTotalTimeoutMultiplier)
    );

    switch (pDevContext->ReadTimeout.ucTimeoutType)
    {
        // no timeout
        case QCSER_READ_TIMEOUT_UNDEF:
        case QCSER_READ_TIMEOUT_CASE_1:
        case QCSER_READ_TIMEOUT_CASE_2:
        case QCSER_READ_TIMEOUT_CASE_7:
        case QCSER_READ_TIMEOUT_CASE_9:
        case QCSER_READ_TIMEOUT_CASE_10:
        {
            timeoutMillisecond = 0L;
            break;
        }
        // constant timeout
        case QCSER_READ_TIMEOUT_CASE_5:
        case QCSER_READ_TIMEOUT_CASE_11:
        {
            timeoutMillisecond = pDevContext->Timeouts.ReadTotalTimeoutConstant;
            break;
        }
        // total timeout
        case QCSER_READ_TIMEOUT_CASE_3:
        case QCSER_READ_TIMEOUT_CASE_8:
        {
            // RI timeout not supported for case 5 & 11, use total timeout
            timeoutMillisecond = (LONGLONG)pDevContext->Timeouts.ReadTotalTimeoutConstant +
                (LONGLONG)pDevContext->Timeouts.ReadTotalTimeoutMultiplier * readLength;
            break;
        }
        // return immediately
        case QCSER_READ_TIMEOUT_CASE_4:
        case QCSER_READ_TIMEOUT_CASE_6:
        default:
        {
            // return immediately if no data is available
            return FALSE;
        }
    }

    if (timeoutMillisecond > 0)
    {
        LARGE_INTEGER readTimeoutValue;
        readTimeoutValue.QuadPart = -10000 * timeoutMillisecond;   // unit: 100ns
        KeSetTimer(&pDevContext->ReadTimer, readTimeoutValue, &pDevContext->ReadTimeoutDpc);
    }
    return TRUE;
}

/****************************************************************************
 *
 * function: QCRD_ReadTimeoutDpc
 *
 * purpose:  DPC routine invoked when the read timer expires. Signals the
 *           read timeout event to wake the read handler thread.
 *
 * arguments:Dpc             = pointer to the DPC object (unused).
 *           DeferredContext = pointer to the device context.
 *           SystemArgument1 = system-supplied argument (unused).
 *           SystemArgument2 = system-supplied argument (unused).
 *
 * returns:  VOID
 *
 ****************************************************************************/
VOID QCRD_ReadTimeoutDpc
(
    IN PKDPC Dpc,
    IN PVOID DeferredContext,
    IN PVOID SystemArgument1,
    IN PVOID SystemArgument2
)
{
    UNREFERENCED_PARAMETER(SystemArgument1);
    UNREFERENCED_PARAMETER(SystemArgument2);
    UNREFERENCED_PARAMETER(Dpc);
    PDEVICE_CONTEXT pDevContext = DeferredContext;

    KeSetEvent(&pDevContext->ReadRequestTimeoutEvent, IO_NO_INCREMENT, FALSE);
}

/****************************************************************************
 *
 * function: QCRD_EvtIoReadCompletionAsync
 *
 * purpose:  WDF completion routine called when a bulk-IN read URB finishes.
 *           Records the number of bytes received, moves the request from
 *           the pending list to the completion list, and signals the read
 *           handler thread.
 *
 * arguments:Request = the completed WDFREQUEST.
 *           Target  = the I/O target that completed the request (unused).
 *           Params  = completion parameters including byte count and status.
 *           Context = pointer to the device context.
 *
 * returns:  VOID
 *
 ****************************************************************************/
VOID QCRD_EvtIoReadCompletionAsync
(
    WDFREQUEST  Request,
    WDFIOTARGET Target,
    PWDF_REQUEST_COMPLETION_PARAMS Params,
    WDFCONTEXT  Context
)
{
    UNREFERENCED_PARAMETER(Target);

    PDEVICE_CONTEXT  pDevContext = (PDEVICE_CONTEXT)Context;
    PREQUEST_CONTEXT pReqContext = QCReqGetContext(Request);    
    NTSTATUS         status = WdfRequestGetStatus(Request);
    size_t           availableLength = 0;
    ULONG            usbdStatus = (Params->Parameters.Usb.Completion != NULL) ? (ULONG)Params->Parameters.Usb.Completion->UsbdStatus : 0;

    if (NT_SUCCESS(status) && Params->Parameters.Usb.Completion != NULL)
    {
        size_t ioLen  = Params->IoStatus.Information;
        size_t usbLen = Params->Parameters.Usb.Completion->Parameters.PipeRead.Length;
        availableLength = (usbLen == 0) ? ioLen : min(ioLen, usbLen);
    }


    if (NT_SUCCESS(status))
    {
        QCSER_DbgPrint
        (
            QCSER_DBG_MASK_READ,
            QCSER_DBG_LEVEL_TRACE,
            ("<%ws> RIRP: QCRD_EvtIoReadCompletionAsync request: 0x%p, len: %llu, status: 0x%x, status2: 0x%x, len2: %llu\n",
            pDevContext->PortName, Request, availableLength, status, Params->IoStatus.Status, Params->IoStatus.Information)
        );
    }
    else
    {
        // request failed
        QCSER_DbgPrint
        (
            QCSER_DBG_MASK_READ,
            QCSER_DBG_LEVEL_ERROR,
            ("<%ws> RIRP: QCRD_EvtIoReadCompletionAsync request FAILED request: 0x%p, len: %llu, status: 0x%x, usbd status: 0x%x, status2: 0x%x, len2: %llu\n",
            pDevContext->PortName, Request, availableLength, status, usbdStatus, Params->IoStatus.Status, Params->IoStatus.Information)
        );
    }

    // forward the request to completion list
    WdfSpinLockAcquire(pDevContext->UrbReadListLock);
    pReqContext->ReadBufferParam->AvailableBytes = availableLength;
    if (QCUTIL_FindEntryInList(&pDevContext->UrbReadPendingList, &pReqContext->Link) == TRUE)
    {
        QCUTIL_RemoveEntryList(&pReqContext->Link, NULL, &pDevContext->UrbReadPendingListLength);
    }
    QCUTIL_InsertTailList(&pDevContext->UrbReadCompletionList, &pReqContext->Link, NULL, &pDevContext->UrbReadCompletionListLength);
    pDevContext->UrbReadCompletionListDataSize += availableLength;
    if (status != STATUS_CANCELLED)
    {
        // cancelled URBs land here en masse on close/purge/D0Exit - not real data backlog
        QCLOG_UpdatePeak(&pDevContext->LogStats.RxPendingPeak, (ULONG)pDevContext->UrbReadCompletionListLength);
    }
    QCSER_DbgPrint
    (
        QCSER_DBG_MASK_READ,
        QCSER_DBG_LEVEL_DETAIL,
        ("<%ws> RIRP: QCRD_EvtIoReadCompletionAsync list len comp: %llu, pend: %llu, free: %llu\n", pDevContext->PortName,
        pDevContext->UrbReadCompletionListLength, pDevContext->UrbReadPendingListLength, pDevContext->UrbReadFreeListLength)
    );
    WdfSpinLockRelease(pDevContext->UrbReadListLock);

    // packet history capture (first QCLOG_HIST_DATA bytes; no formatting on this path)
    QCLOG_RecordPacket(pDevContext, QCLOG_DIR_RX, status, usbdStatus, (ULONG)availableLength,
                       NT_SUCCESS(status) ? pReqContext->ReadBufferParam->pReadBuffer : NULL);

    if (NT_SUCCESS(status) && availableLength > 0)
    {
        // print RX data here
        QCUTIL_PrintBytes(pReqContext->ReadBufferParam->pReadBuffer, 128, (ULONG)availableLength, "RxData", QCSER_DBG_MASK_RDATA, QCSER_DBG_LEVEL_TRACE, pDevContext);
    }

    KeSetEvent(&pDevContext->ReadRequestCompletionEvent, IO_NO_INCREMENT, FALSE);
}
