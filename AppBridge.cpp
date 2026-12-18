/*
Filename: AppBridge.cpp
Abstract: Handles user-mode requests from the companion app, intercepts internal
          handshakes from the HID minidriver, and processes WriteFile requests
          at PASSIVE_LEVEL using WDF_OBJECT_ATTRIBUTES to prevent DPC deadlocks.
*/

#include "AppBridge.h"
#include "Device.h"
#include "Shared.h"
#include "WiimoteInfo.h"
#include "Trace.h"
#include "hidminiport.h"
#include "Bluetooth.h"

#ifndef WIIMOTE_ASYNC_WRITES
#define WIIMOTE_ASYNC_WRITES 1
#endif

#define MAX_PENDING_AUDIO_WRITES 4
#define MAX_PENDING_WRITES       16

EVT_WDF_IO_QUEUE_IO_DEVICE_CONTROL AppBridgeIoDeviceControl;
EVT_WDF_IO_QUEUE_IO_INTERNAL_DEVICE_CONTROL AppBridgeIoInternalDeviceControl;
EVT_WDF_IO_QUEUE_IO_WRITE AppBridgeIoWrite;

NTSTATUS AppBridgeCreateQueues(_In_ WDFDEVICE Device, _In_ PDEVICE_CONTEXT DeviceContext)
{
    NTSTATUS Status;
    WDF_IO_QUEUE_CONFIG QueueConfig;
    WDF_OBJECT_ATTRIBUTES QueueAttributes;
    WDFQUEUE Queue;
    UNREFERENCED_PARAMETER(DeviceContext);

    WDF_IO_QUEUE_CONFIG_INIT(&QueueConfig, WdfIoQueueDispatchParallel);

    QueueConfig.EvtIoDeviceControl = AppBridgeIoDeviceControl;
    QueueConfig.EvtIoInternalDeviceControl = AppBridgeIoInternalDeviceControl;
    QueueConfig.EvtIoWrite = AppBridgeIoWrite;

    WDF_OBJECT_ATTRIBUTES_INIT(&QueueAttributes);
    QueueAttributes.ExecutionLevel = WdfExecutionLevelPassive;

    Status = WdfIoQueueCreate(Device, &QueueConfig, &QueueAttributes, &Queue);
    if (!NT_SUCCESS(Status))
    {
        TraceStatus("AppBridgeCreateQueues failed", Status);
        return Status;
    }

    WdfDeviceConfigureRequestDispatching(Device, Queue, WdfRequestTypeDeviceControl);
    WdfDeviceConfigureRequestDispatching(Device, Queue, WdfRequestTypeDeviceControlInternal);
    WdfDeviceConfigureRequestDispatching(Device, Queue, WdfRequestTypeWrite);

    return Status;
}

VOID AppBridgeIoInternalDeviceControl(_In_ WDFQUEUE Queue, _In_ WDFREQUEST Request, _In_ size_t OutputBufferLength, _In_ size_t InputBufferLength, _In_ ULONG IoControlCode)
{
    UNREFERENCED_PARAMETER(OutputBufferLength);
    UNREFERENCED_PARAMETER(InputBufferLength);

    if (IoControlCode == IOCTL_WIIMOTE_ADDRESSES)
    {
        Trace("Intercepted IOCTL_WIIMOTE_ADDRESSES from HID Minidriver.");
        WdfRequestComplete(Request, STATUS_SUCCESS);
    }
    else
    {
        WDF_REQUEST_SEND_OPTIONS SendOptions;
        WDF_REQUEST_SEND_OPTIONS_INIT(&SendOptions, WDF_REQUEST_SEND_OPTION_SEND_AND_FORGET);

        if (!WdfRequestSend(Request, WdfDeviceGetIoTarget(WdfIoQueueGetDevice(Queue)), &SendOptions))
        {
            WdfRequestComplete(Request, WdfRequestGetStatus(Request));
        }
    }
}

VOID AppBridgeIoWrite(_In_ WDFQUEUE Queue, _In_ WDFREQUEST Request, _In_ size_t Length)
{
    WDFDEVICE Device = WdfIoQueueGetDevice(Queue);
    PDEVICE_CONTEXT DeviceContext = GetDeviceContext(Device);
    PBLUETOOTH_DEVICE_CONTEXT BluetoothContext = &(DeviceContext->BluetoothContext);

    // PATCH: never block write path on BluetoothCheckAndConnect; fail fast if disconnected
    if (BluetoothContext->ConnectionState != WiimoteStateConnected)
    {
        WdfRequestComplete(Request, STATUS_DEVICE_NOT_CONNECTED);
        return;
    }

    PVOID inputBuffer = NULL;
    size_t inputBufferLength = 0;
    NTSTATUS Status = WdfRequestRetrieveInputBuffer(Request, Length, &inputBuffer, &inputBufferLength);
    if (!NT_SUCCESS(Status))
    {
        WdfRequestComplete(Request, Status);
        return;
    }

#if WIIMOTE_ASYNC_WRITES
    {
        // Never let output reports pile up in the Bluetooth stack: a long backlog is purged
        // at DISPATCH_LEVEL on disconnect and trips the DPC watchdog (0x133).
        BOOLEAN IsAudio = (inputBufferLength > 0 && ((PUCHAR)inputBuffer)[0] == 0x18);
        LONG Pending = ReadAcquire(&BluetoothContext->PendingWrites);
        if (Pending >= (IsAudio ? MAX_PENDING_AUDIO_WRITES : MAX_PENDING_WRITES))
        {
            // Late audio is useless, so drop it quietly. Report other drops so they can be retried.
            if (IsAudio) WdfRequestCompleteWithInformation(Request, STATUS_SUCCESS, inputBufferLength);
            else WdfRequestComplete(Request, STATUS_DEVICE_BUSY);
            return;
        }

        WDFREQUEST BrbRequest = NULL;
        WDFMEMORY BrbMemory = NULL;
        PVOID BrbBuffer = NULL;

        Status = BluetoothCreateRequestAndBuffer(Device, DeviceContext->IoTarget, inputBufferLength + 1, &BrbRequest, &BrbMemory, &BrbBuffer);
        if (!NT_SUCCESS(Status))
        {
            WdfRequestComplete(Request, Status);
            return;
        }

        ((PUCHAR)BrbBuffer)[0] = 0xA2;
        RtlCopyMemory(((PUCHAR)BrbBuffer) + 1, inputBuffer, inputBufferLength);

        Status = BluetoothTransferToDevice(DeviceContext, BrbRequest, BrbMemory, FALSE);
        // Report the byte count. Without it WriteFile returns 0 bytes written and the DLL
        // resends the LED report on every 4 ms poll.
        WdfRequestCompleteWithInformation(Request, Status, NT_SUCCESS(Status) ? inputBufferLength : 0);
        return;
    }
#else
    WDFMEMORY Memory;
    Status = WdfMemoryCreate(WDF_NO_OBJECT_ATTRIBUTES, NonPagedPool, BLUETOOTH_POOL_TAG, inputBufferLength + 1, &Memory, NULL);
    if (!NT_SUCCESS(Status))
    {
        WdfRequestComplete(Request, Status);
        return;
    }

    PUCHAR buffer = (PUCHAR)WdfMemoryGetBuffer(Memory, NULL);
    buffer[0] = 0xA2;
    RtlCopyMemory(buffer + 1, inputBuffer, inputBufferLength);

    Status = BluetoothTransferToDevice(DeviceContext, NULL, Memory, TRUE);

    WdfObjectDelete(Memory);

    WdfRequestComplete(Request, Status);
#endif
}

VOID AppBridgeIoDeviceControl(_In_ WDFQUEUE Queue, _In_ WDFREQUEST Request, _In_ size_t OutputBufferLength, _In_ size_t InputBufferLength, _In_ ULONG IoControlCode)
{
    UNREFERENCED_PARAMETER(InputBufferLength);
    WDFDEVICE Device = WdfIoQueueGetDevice(Queue);
    PDEVICE_CONTEXT DeviceContext = GetDeviceContext(Device);
    PBLUETOOTH_DEVICE_CONTEXT BluetoothContext = &(DeviceContext->BluetoothContext);

    if (IoControlCode == IOCTL_WIIMOTE_GET_STATE)
    {
        if (OutputBufferLength < sizeof(InputReport37))
        {
            WdfRequestComplete(Request, STATUS_BUFFER_TOO_SMALL);
            return;
        }

        // PATCH: only kick connect when completely disconnected, never while already Connecting
        if (BluetoothContext->ConnectionState == WiimoteStateDisconnected)
        {
            BluetoothCheckAndConnect(DeviceContext);
        }

        PVOID Buffer = NULL;
        NTSTATUS Status = WdfRequestRetrieveOutputBuffer(Request, sizeof(InputReport37), &Buffer, NULL);

        if (NT_SUCCESS(Status) && Buffer != NULL)
        {
            if (BluetoothContext->ConnectionState == WiimoteStateConnected)
            {
                RtlCopyMemory(Buffer, &(DeviceContext->WiimoteContext.CurrentState), sizeof(InputReport37));
            }
            else
            {
                RtlZeroMemory(Buffer, sizeof(InputReport37));
            }
            WdfRequestCompleteWithInformation(Request, Status, sizeof(InputReport37));
        }
        else
        {
            WdfRequestComplete(Request, Status);
        }
    }
    else if (IoControlCode == IOCTL_WIIMOTE_GET_INFO)
    {
        if (OutputBufferLength < sizeof(WIIMOTE_BRIDGE_INFO))
        {
            WdfRequestComplete(Request, STATUS_BUFFER_TOO_SMALL);
            return;
        }

        PVOID Buffer = NULL;
        NTSTATUS Status = WdfRequestRetrieveOutputBuffer(Request, sizeof(WIIMOTE_BRIDGE_INFO), &Buffer, NULL);
        if (NT_SUCCESS(Status) && Buffer != NULL)
        {
            PWIIMOTE_BRIDGE_INFO Info = (PWIIMOTE_BRIDGE_INFO)Buffer;
            RtlZeroMemory(Info, sizeof(*Info));
            Info->Version = 1;
            Info->Connected = (BluetoothContext->ConnectionState == WiimoteStateConnected) ? 1 : 0;
            Info->BluetoothAddress = (ULONGLONG)BluetoothContext->DeviceAddress;
            Info->ConnectedSince = Info->Connected ? BluetoothContext->ConnectedSince.QuadPart : 0;
            WdfRequestCompleteWithInformation(Request, STATUS_SUCCESS, sizeof(WIIMOTE_BRIDGE_INFO));
        }
        else
        {
            WdfRequestComplete(Request, Status);
        }
    }
    else if (IoControlCode == IOCTL_WIIMOTE_INITIALIZE)
    {
        Trace("Received IOCTL_WIIMOTE_INITIALIZE from Companion App - Checking connection state & initializing...");
        if (BluetoothContext->ConnectionState == WiimoteStateDisconnected)
        {
            BluetoothCheckAndConnect(DeviceContext);
        }
        WiimoteStart(DeviceContext);
        WdfRequestComplete(Request, STATUS_SUCCESS);
    }
    else
    {
        WDF_REQUEST_SEND_OPTIONS SendOptions;
        WDF_REQUEST_SEND_OPTIONS_INIT(&SendOptions, WDF_REQUEST_SEND_OPTION_SEND_AND_FORGET);

        if (!WdfRequestSend(Request, WdfDeviceGetIoTarget(Device), &SendOptions))
        {
            NTSTATUS Status = WdfRequestGetStatus(Request);
            WdfRequestComplete(Request, Status);
        }
    }
}