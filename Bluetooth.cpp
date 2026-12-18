/*
Filename: Bluetooth.cpp
Abstract: Manages Bluetooth L2CAP connection handling, asynchronous packet reads,
          and robust active scanning/reconnection logic for paired Wiimotes.
*/

#include <initguid.h>
#include "Bluetooth.h"
#include "Device.h"
#include "Trace.h"

// PATCH: tunables
#define WIIMOTE_RECONNECT_THROTTLE_100NS   5000000LL     // 500 ms between connection checks

EVT_WDF_REQUEST_COMPLETION_ROUTINE ControlChannelCompletion;
EVT_WDF_REQUEST_COMPLETION_ROUTINE InterruptChannelCompletion;
VOID L2CAPCallback(_In_ PVOID Context, _In_ INDICATION_CODE Indication, _In_ PINDICATION_PARAMETERS Parameters);
EVT_WDF_REQUEST_COMPLETION_ROUTINE TransferToDeviceCompletion;
EVT_WDF_REQUEST_COMPLETION_ROUTINE ReadFromDeviceCompletion;
KDEFERRED_ROUTINE ReaderDpcRoutine;
static VOID BluetoothCloseChannelsLocked(_In_ PDEVICE_CONTEXT DeviceContext);
static VOID ReaderSubmit(_In_ PDEVICE_CONTEXT DeviceContext);

static VOID BluetoothDisconnectWorkItem(_In_ WDFWORKITEM WorkItem)
{
    WDFDEVICE device = (WDFDEVICE)WdfWorkItemGetParentObject(WorkItem);
    PDEVICE_CONTEXT DeviceContext = GetDeviceContext(device);
    PBLUETOOTH_DEVICE_CONTEXT BluetoothContext = &(DeviceContext->BluetoothContext);

    KIRQL oldIrql;
    KeAcquireSpinLock(&BluetoothContext->StateLock, &oldIrql);
    BluetoothContext->DisconnectCleanupQueued = FALSE;
    KeReleaseSpinLock(&BluetoothContext->StateLock, oldIrql);

    // Let any pending open finish so that we own every handle before closing
    KeWaitForSingleObject(&BluetoothContext->OpenIdle, Executive, KernelMode, FALSE, NULL);

    WdfWaitLockAcquire(BluetoothContext->ChannelLock, NULL);
    // A newer connection may already exist. Only clean up if we are still disconnected.
    if (BluetoothContext->ConnectionState == WiimoteStateDisconnected &&
        KeReadStateEvent(&BluetoothContext->OpenIdle))
    {
        BluetoothCloseChannelsLocked(DeviceContext);
        WiimoteReset(DeviceContext);
        SignalDeviceIsGone(DeviceContext);
    }
    WdfWaitLockRelease(BluetoothContext->ChannelLock);
}

VOID BluetoothQueueDisconnectCleanup(_In_ PDEVICE_CONTEXT DeviceContext)
{
    PBLUETOOTH_DEVICE_CONTEXT BluetoothContext = &(DeviceContext->BluetoothContext);
    KIRQL oldIrql;
    KeAcquireSpinLock(&BluetoothContext->StateLock, &oldIrql);
    if (BluetoothContext->DisconnectCleanupQueued || BluetoothContext->DisconnectWorkItem == NULL)
    {
        KeReleaseSpinLock(&BluetoothContext->StateLock, oldIrql);
        return;
    }
    BluetoothContext->DisconnectCleanupQueued = TRUE;
    KeReleaseSpinLock(&BluetoothContext->StateLock, oldIrql);

    WdfWorkItemEnqueue(BluetoothContext->DisconnectWorkItem);
}

static VOID BluetoothSetDisconnectedLocked(
    _Inout_ PBLUETOOTH_DEVICE_CONTEXT BluetoothContext,
    _In_ BOOLEAN RemoteDrop)
{
    // Handles are deliberately kept: every opened channel must still be closed.
    BluetoothContext->ConnectionState = WiimoteStateDisconnected;
    BluetoothContext->ConnectedSince.QuadPart = 0;
    if (RemoteDrop)
    {
        BluetoothContext->RemoteDisconnected = TRUE;
    }
}

NTSTATUS GetVendorAndProductID(_In_ WDFIOTARGET IoTarget, _Out_ USHORT* VendorID, _Out_ USHORT* ProductID)
{
    NTSTATUS Status = STATUS_SUCCESS;
    WDF_MEMORY_DESCRIPTOR EnumInfoMemDescriptor;
    BTH_ENUMERATOR_INFO EnumInfo;

    RtlZeroMemory(&EnumInfo, sizeof(EnumInfo));
    WDF_MEMORY_DESCRIPTOR_INIT_BUFFER(&EnumInfoMemDescriptor, &EnumInfo, sizeof(EnumInfo));

    Status = WdfIoTargetSendInternalIoctlSynchronously(
        IoTarget, NULL, IOCTL_INTERNAL_BTHENUM_GET_ENUMINFO, NULL, &EnumInfoMemDescriptor, NULL, NULL);

    if (!NT_SUCCESS(Status))
    {
        return Status;
    }

    (*ProductID) = EnumInfo.Pid;
    (*VendorID) = EnumInfo.Vid;

    return Status;
}

NTSTATUS BluetoothPrepare(_In_ PDEVICE_CONTEXT DeviceContext)
{
    NTSTATUS Status = STATUS_SUCCESS;
    PBLUETOOTH_DEVICE_CONTEXT BluetoothContext = &(DeviceContext->BluetoothContext);
    WDF_MEMORY_DESCRIPTOR DeviceInfoMemDescriptor;
    BTH_DEVICE_INFO DeviceInfo;

    KeInitializeSpinLock(&BluetoothContext->StateLock);   // PATCH
    BluetoothContext->RemoteDisconnected = FALSE;        // PATCH
    BluetoothContext->DisconnectCleanupQueued = FALSE;   // PATCH
    BluetoothContext->ActiveIoCount = 0;                 // PATCH
    BluetoothContext->PendingWrites = 0;
    BluetoothContext->ControlChannelHandle = NULL;
    BluetoothContext->InterruptChannelHandle = NULL;
    BluetoothContext->ConnectionState = WiimoteStateDisconnected;
    BluetoothContext->LastConnectAttemptTime.QuadPart = 0;
    BluetoothContext->ConnectedSince.QuadPart = 0;
    BluetoothContext->Stopping = FALSE;
    KeInitializeEvent(&BluetoothContext->OpenIdle, NotificationEvent, TRUE);
    KeInitializeEvent(&BluetoothContext->ReaderIdle, NotificationEvent, TRUE);
    KeInitializeDpc(&BluetoothContext->ReaderDpc, ReaderDpcRoutine, DeviceContext);

    {
        WDF_OBJECT_ATTRIBUTES attrs;
        WDF_OBJECT_ATTRIBUTES_INIT(&attrs);
        attrs.ParentObject = DeviceContext->Device;

        if (BluetoothContext->ChannelLock == NULL)
        {
            Status = WdfWaitLockCreate(&attrs, &BluetoothContext->ChannelLock);
            if (!NT_SUCCESS(Status)) return Status;
        }
        if (BluetoothContext->ReaderRequest == NULL)
        {
            Status = WdfRequestCreate(&attrs, DeviceContext->IoTarget, &BluetoothContext->ReaderRequest);
            if (!NT_SUCCESS(Status)) return Status;
        }
        if (BluetoothContext->ReaderMemory == NULL)
        {
            Status = WdfMemoryCreatePreallocated(&attrs, &BluetoothContext->ReaderBrb,
                sizeof(BluetoothContext->ReaderBrb), &BluetoothContext->ReaderMemory);
            if (!NT_SUCCESS(Status)) return Status;
        }
    }

    if (BluetoothContext->DisconnectWorkItem == NULL)
    {
        WDF_WORKITEM_CONFIG wiConfig;
        WDF_OBJECT_ATTRIBUTES wiAttrs;
        WDF_WORKITEM_CONFIG_INIT(&wiConfig, BluetoothDisconnectWorkItem);
        wiConfig.AutomaticSerialization = FALSE;
        WDF_OBJECT_ATTRIBUTES_INIT(&wiAttrs);
        wiAttrs.ParentObject = DeviceContext->Device;
        Status = WdfWorkItemCreate(&wiConfig, &wiAttrs, &BluetoothContext->DisconnectWorkItem);
        if (!NT_SUCCESS(Status))
        {
            return Status;
        }
    }

    Status = WdfFdoQueryForInterface(
        DeviceContext->Device, &GUID_BTHDDI_PROFILE_DRIVER_INTERFACE,
        (PINTERFACE)(&(BluetoothContext->ProfileDriverInterface)),
        sizeof(BluetoothContext->ProfileDriverInterface),
        BTHDDI_PROFILE_DRIVER_INTERFACE_VERSION_FOR_QI, NULL);

    if (!NT_SUCCESS(Status))
    {
        return Status;
    }

    RtlZeroMemory(&DeviceInfo, sizeof(DeviceInfo));
    WDF_MEMORY_DESCRIPTOR_INIT_BUFFER(&DeviceInfoMemDescriptor, &DeviceInfo, sizeof(DeviceInfo));

    Status = WdfIoTargetSendInternalIoctlSynchronously(
        DeviceContext->IoTarget, NULL, IOCTL_INTERNAL_BTHENUM_GET_DEVINFO, NULL, &DeviceInfoMemDescriptor, NULL, NULL);

    if (!NT_SUCCESS(Status))
    {
        return Status;
    }

    BluetoothContext->DeviceAddress = DeviceInfo.address;
    Status = RtlStringCchPrintfW(BluetoothContext->DeviceAddressStringBuffer, BLUETOOTH_ADDRESS_STRING_SIZE, L"%012I64x", DeviceInfo.address);
    if (!NT_SUCCESS(Status)) return Status;
    Status = RtlUnicodeStringInit(&BluetoothContext->DeviceAddressString, BluetoothContext->DeviceAddressStringBuffer);
    if (!NT_SUCCESS(Status)) return Status;

    size_t NameLength;
    Status = RtlStringCbLengthA(DeviceInfo.name, BTH_MAX_NAME_SIZE, &NameLength);
    if (!NT_SUCCESS(Status)) return Status;

    ULONG bytesConverted = 0;
    Status = RtlUTF8ToUnicodeN(BluetoothContext->DeviceNameStringBuffer, BTH_MAX_NAME_SIZE * sizeof(WCHAR), &bytesConverted, DeviceInfo.name, (ULONG)NameLength);
    if (!NT_SUCCESS(Status)) return Status;

    Status = RtlUnicodeStringInit(&BluetoothContext->DeviceNameString, BluetoothContext->DeviceNameStringBuffer);
    if (!NT_SUCCESS(Status)) return Status;

    return STATUS_SUCCESS;
}

BOOLEAN BluetoothIsDeviceConnected(_In_ PDEVICE_CONTEXT DeviceContext)
{
    BTH_DEVICE_INFO DeviceInfo;
    WDF_MEMORY_DESCRIPTOR DeviceInfoMemDescriptor;

    RtlZeroMemory(&DeviceInfo, sizeof(DeviceInfo));
    WDF_MEMORY_DESCRIPTOR_INIT_BUFFER(&DeviceInfoMemDescriptor, &DeviceInfo, sizeof(DeviceInfo));

    NTSTATUS Status = WdfIoTargetSendInternalIoctlSynchronously(
        DeviceContext->IoTarget, NULL, IOCTL_INTERNAL_BTHENUM_GET_DEVINFO, NULL, &DeviceInfoMemDescriptor, NULL, NULL);

    if (NT_SUCCESS(Status))
    {
        if ((DeviceInfo.flags & BTH_DEVICE_CONNECTED) || (DeviceInfo.flags & BDIF_CONNECTED))
        {
            Trace("Bluetooth Hardware Status: MAC %012I64x IS CONNECTED (flags=0x%x)", DeviceInfo.address, DeviceInfo.flags);
            return TRUE;
        }
        else
        {
            Trace("Bluetooth Hardware Status: MAC %012I64x is DISCONNECTED (flags=0x%x)", DeviceInfo.address, DeviceInfo.flags);
        }
    }
    else
    {
        TraceStatus("IOCTL_INTERNAL_BTHENUM_GET_DEVINFO query failed", Status);
    }

    return FALSE;
}

NTSTATUS BluetoothCheckAndConnect(_In_ PDEVICE_CONTEXT DeviceContext)
{
    PBLUETOOTH_DEVICE_CONTEXT BluetoothContext = &(DeviceContext->BluetoothContext);
    NTSTATUS Status = STATUS_SUCCESS;
    LARGE_INTEGER CurrentTime;
    KIRQL oldIrql;

    if (BluetoothContext->ConnectionState == WiimoteStateConnected) return STATUS_SUCCESS;

    WdfWaitLockAcquire(BluetoothContext->ChannelLock, NULL);
    KeQuerySystemTime(&CurrentTime);

    if (BluetoothContext->Stopping)
    {
        Status = STATUS_DEVICE_NOT_CONNECTED;
    }
    else if (!KeReadStateEvent(&BluetoothContext->OpenIdle) ||
        BluetoothContext->ConnectionState == WiimoteStateConnected)
    {
        // An attempt is still pending (never start a second one on top of it), or we are done
        Status = STATUS_SUCCESS;
    }
    else if ((CurrentTime.QuadPart - BluetoothContext->LastConnectAttemptTime.QuadPart) < WIIMOTE_RECONNECT_THROTTLE_100NS)
    {
        Status = STATUS_DEVICE_NOT_CONNECTED;
    }
    else
    {
        BluetoothContext->LastConnectAttemptTime = CurrentTime;

        // Close anything left over from the previous connection
        BluetoothCloseChannelsLocked(DeviceContext);

        if (BluetoothIsDeviceConnected(DeviceContext))
        {
            Trace("Opening L2CAP channels for Wiimote %wZ...", &BluetoothContext->DeviceAddressString);

            KeAcquireSpinLock(&BluetoothContext->StateLock, &oldIrql);
            BluetoothContext->RemoteDisconnected = FALSE;
            BluetoothContext->ConnectionState = WiimoteStateConnecting;
            KeReleaseSpinLock(&BluetoothContext->StateLock, oldIrql);

            KeClearEvent(&BluetoothContext->OpenIdle);
            Status = BluetoothOpenChannels(DeviceContext);
            if (!NT_SUCCESS(Status))
            {
                KeAcquireSpinLock(&BluetoothContext->StateLock, &oldIrql);
                BluetoothSetDisconnectedLocked(BluetoothContext, FALSE);
                KeReleaseSpinLock(&BluetoothContext->StateLock, oldIrql);
                WiimoteReset(DeviceContext);
                KeSetEvent(&BluetoothContext->OpenIdle, IO_NO_INCREMENT, FALSE);
            }
        }
        else
        {
            WiimoteReset(DeviceContext);
            Status = STATUS_DEVICE_NOT_CONNECTED;
        }
    }

    WdfWaitLockRelease(BluetoothContext->ChannelLock);
    return Status;
}

NTSTATUS BluetoothStartReconnectionLoop(_In_ PDEVICE_CONTEXT DeviceContext)
{
    DeviceContext->BluetoothContext.Stopping = FALSE;
    // "Not connected yet" must not fail D0Entry; the app's IOCTLs retry later
    (VOID)BluetoothCheckAndConnect(DeviceContext);
    return STATUS_SUCCESS;
}

VOID BluetoothStopReconnectionLoop(_In_ PDEVICE_CONTEXT DeviceContext)
{
    PBLUETOOTH_DEVICE_CONTEXT BluetoothContext = &(DeviceContext->BluetoothContext);

    WdfWaitLockAcquire(BluetoothContext->ChannelLock, NULL);
    BluetoothContext->Stopping = TRUE;
    WdfWaitLockRelease(BluetoothContext->ChannelLock);

    // Never leave D0 with an open request or a cleanup work item still running
    KeWaitForSingleObject(&BluetoothContext->OpenIdle, Executive, KernelMode, FALSE, NULL);
    WdfWorkItemFlush(BluetoothContext->DisconnectWorkItem);

    BluetoothCloseChannels(DeviceContext);
    WiimoteReset(DeviceContext);
}

NTSTATUS CreateRequest(_In_ WDFDEVICE Device, _In_ WDFIOTARGET IoTarget, _Outptr_ WDFREQUEST* Request)
{
    WDF_OBJECT_ATTRIBUTES Attributes;
    WDF_OBJECT_ATTRIBUTES_INIT(&Attributes);
    Attributes.ParentObject = Device;
    return WdfRequestCreate(&Attributes, IoTarget, Request);
}

NTSTATUS CreateBuffer(_In_ WDFREQUEST Request, _In_ SIZE_T BufferSize, _Outptr_ WDFMEMORY* Memory, _Outptr_opt_result_buffer_(BufferSize) PVOID* Buffer)
{
    WDF_OBJECT_ATTRIBUTES Attributes;
    WDF_OBJECT_ATTRIBUTES_INIT(&Attributes);
    Attributes.ParentObject = Request;
    return WdfMemoryCreate(&Attributes, NonPagedPool, BLUETOOTH_POOL_TAG, BufferSize, Memory, Buffer);
}

NTSTATUS BluetoothCreateRequestAndBuffer(_In_ WDFDEVICE Device, _In_ WDFIOTARGET IoTarget, _In_ SIZE_T BufferSize, _Outptr_ WDFREQUEST* Request, _Outptr_ WDFMEMORY* Memory, _Outptr_opt_result_buffer_(BufferSize) PVOID* Buffer)
{
    NTSTATUS Status = CreateRequest(Device, IoTarget, Request);
    if (!NT_SUCCESS(Status)) return Status;

    Status = CreateBuffer((*Request), BufferSize, Memory, Buffer);
    if (!NT_SUCCESS(Status))
    {
        WdfObjectDelete(*Request);
        (*Request) = NULL;
    }
    return Status;
}

NTSTATUS PrepareRequest(_In_ WDFIOTARGET IoTarget, _In_ struct _BRB* BRB, _In_ WDFREQUEST Request)
{
    WDF_OBJECT_ATTRIBUTES MemoryAttributes;
    WDFMEMORY Memory = NULL;

    WDF_OBJECT_ATTRIBUTES_INIT(&MemoryAttributes);
    MemoryAttributes.ParentObject = Request;

    NTSTATUS Status = WdfMemoryCreatePreallocated(&MemoryAttributes, BRB, sizeof(*BRB), &Memory);
    if (!NT_SUCCESS(Status)) return Status;

    return WdfIoTargetFormatRequestForInternalIoctlOthers(IoTarget, Request, IOCTL_INTERNAL_BTH_SUBMIT_BRB, Memory, NULL, NULL, NULL, NULL, NULL);
}

NTSTATUS SendBRB(_In_ PDEVICE_CONTEXT DeviceContext, _In_opt_ WDFREQUEST OptRequest, _In_ struct _BRB* BRB, _In_ PFN_WDF_REQUEST_COMPLETION_ROUTINE CompletionRoutine)
{
    NTSTATUS Status = STATUS_SUCCESS;
    WDFREQUEST Request;

    if (OptRequest == NULL)
    {
        Status = CreateRequest(DeviceContext->Device, DeviceContext->IoTarget, &Request);
        if (!NT_SUCCESS(Status)) return Status;
    }
    else
    {
        Request = OptRequest;
    }

    Status = PrepareRequest(DeviceContext->IoTarget, BRB, Request);
    if (!NT_SUCCESS(Status))
    {
        WdfObjectDelete(Request);
        return Status;
    }

    WdfRequestSetCompletionRoutine(Request, CompletionRoutine, BRB);

    if (!WdfRequestSend(Request, DeviceContext->IoTarget, WDF_NO_SEND_OPTIONS))
    {
        Status = WdfRequestGetStatus(Request);
        WdfObjectDelete(Request);
    }
    return Status;
}

NTSTATUS SendBRBSynchronous(_In_ PDEVICE_CONTEXT DeviceContext, _In_opt_ WDFREQUEST OptRequest, _In_ struct _BRB* BRB, _In_ BOOLEAN UseTimeout = TRUE)
{
    NTSTATUS Status = STATUS_SUCCESS;
    WDF_REQUEST_SEND_OPTIONS SendOptions;
    WDFREQUEST Request;

    if (OptRequest == NULL)
    {
        Status = CreateRequest(DeviceContext->Device, DeviceContext->IoTarget, &Request);
        if (!NT_SUCCESS(Status)) return Status;
    }
    else
    {
        Request = OptRequest;
    }

    Status = PrepareRequest(DeviceContext->IoTarget, BRB, Request);
    if (!NT_SUCCESS(Status))
    {
        WdfObjectDelete(Request);
        return Status;
    }

    Status = WdfRequestAllocateTimer(Request);
    if (!NT_SUCCESS(Status))
    {
        WdfObjectDelete(Request);
        return Status;
    }

    WDF_REQUEST_SEND_OPTIONS_INIT(&SendOptions, WDF_REQUEST_SEND_OPTION_SYNCHRONOUS);
    if (UseTimeout)
    {
        WDF_REQUEST_SEND_OPTIONS_SET_TIMEOUT(&SendOptions, SYNCHRONOUS_CALL_TIMEOUT);
    }

    WdfRequestSend(Request, DeviceContext->IoTarget, &SendOptions);
    Status = WdfRequestGetStatus(Request);

    if (OptRequest == NULL || !NT_SUCCESS(Status))
    {
        WdfObjectDelete(Request);
    }
    return Status;
}

VOID CleanUpCompletedRequest(_In_ WDFREQUEST Request, _In_ WDFIOTARGET IoTarget, _In_ WDFCONTEXT Context)
{
    PDEVICE_CONTEXT DeviceContext = GetDeviceContext(WdfIoTargetGetDevice(IoTarget));
    PBLUETOOTH_DEVICE_CONTEXT BluetoothContext = &(DeviceContext->BluetoothContext);
    struct _BRB* UsedBRB = (struct _BRB*)Context;

    WdfObjectDelete(Request);
    BluetoothContext->ProfileDriverInterface.BthFreeBrb(UsedBRB);
}

VOID L2CAPCallback(_In_ PVOID Context, _In_ INDICATION_CODE Indication, _In_ PINDICATION_PARAMETERS Parameters)
{
    PDEVICE_CONTEXT DeviceContext = (PDEVICE_CONTEXT)Context;
    PBLUETOOTH_DEVICE_CONTEXT BluetoothContext = &(DeviceContext->BluetoothContext);
    UNREFERENCED_PARAMETER(Parameters);

    Trace("L2CAP Channel Callback - Indication: 0x%x", Indication);

    if (Indication == IndicationRemoteDisconnect)
    {
        Trace("Wiimote Remote Disconnect detected! Resetting state & scheduling reconnection scan...");

        KIRQL oldIrql;
        KeAcquireSpinLock(&BluetoothContext->StateLock, &oldIrql);
        BluetoothSetDisconnectedLocked(BluetoothContext, TRUE);
        KeReleaseSpinLock(&BluetoothContext->StateLock, oldIrql);

        BluetoothQueueDisconnectCleanup(DeviceContext);
    }
}

NTSTATUS OpenChannel(_In_ PDEVICE_CONTEXT DeviceContext, _In_opt_ struct _BRB* PreAllocatedBRB, _In_ BYTE PSM, _In_opt_ PFNBTHPORT_INDICATION_CALLBACK ChannelCallback, _In_ PFN_WDF_REQUEST_COMPLETION_ROUTINE ChannelCompletion)
{
    NTSTATUS Status = STATUS_SUCCESS;
    PBLUETOOTH_DEVICE_CONTEXT BluetoothContext = &(DeviceContext->BluetoothContext);
    struct _BRB_L2CA_OPEN_CHANNEL* BRBOpenChannel;

    if (PreAllocatedBRB == NULL)
    {
        BRBOpenChannel = (struct _BRB_L2CA_OPEN_CHANNEL*)BluetoothContext->ProfileDriverInterface.BthAllocateBrb(BRB_L2CA_OPEN_CHANNEL, BLUETOOTH_POOL_TAG);
        if (BRBOpenChannel == NULL) return STATUS_INSUFFICIENT_RESOURCES;
    }
    else
    {
        BluetoothContext->ProfileDriverInterface.BthReuseBrb(PreAllocatedBRB, BRB_L2CA_OPEN_CHANNEL);
        BRBOpenChannel = (struct _BRB_L2CA_OPEN_CHANNEL*)PreAllocatedBRB;
    }

    BRBOpenChannel->BtAddress = BluetoothContext->DeviceAddress;
    BRBOpenChannel->Psm = PSM;
    BRBOpenChannel->ChannelFlags = 0;
    BRBOpenChannel->ConfigOut.Flags = 0;
    BRBOpenChannel->ConfigOut.Mtu.Max = L2CAP_DEFAULT_MTU;
    BRBOpenChannel->ConfigOut.Mtu.Min = L2CAP_MIN_MTU;
    BRBOpenChannel->ConfigOut.Mtu.Preferred = L2CAP_DEFAULT_MTU;
    BRBOpenChannel->ConfigOut.FlushTO.Max = L2CAP_DEFAULT_FLUSHTO;
    BRBOpenChannel->ConfigOut.FlushTO.Min = L2CAP_MIN_FLUSHTO;
    BRBOpenChannel->ConfigOut.FlushTO.Preferred = L2CAP_DEFAULT_FLUSHTO;
    BRBOpenChannel->ConfigOut.ExtraOptions = 0;
    BRBOpenChannel->ConfigOut.NumExtraOptions = 0;
    BRBOpenChannel->ConfigOut.LinkTO = 1;
    BRBOpenChannel->IncomingQueueDepth = 50;
    BRBOpenChannel->ReferenceObject = (PVOID)WdfDeviceWdmGetDeviceObject(DeviceContext->Device);

    if (ChannelCallback != NULL)
    {
        BRBOpenChannel->CallbackFlags = CALLBACK_DISCONNECT;
        BRBOpenChannel->Callback = ChannelCallback;
        BRBOpenChannel->CallbackContext = (PVOID)DeviceContext;
    }

    Status = SendBRB(DeviceContext, NULL, (struct _BRB*)BRBOpenChannel, ChannelCompletion);
    if (!NT_SUCCESS(Status))
    {
        BluetoothContext->ProfileDriverInterface.BthFreeBrb((struct _BRB*)BRBOpenChannel);
    }
    return Status;
}

// Ends a failed or abandoned open sequence. May run at DISPATCH_LEVEL, so closing is deferred.
static VOID BluetoothFailOpen(_In_ PDEVICE_CONTEXT DeviceContext)
{
    PBLUETOOTH_DEVICE_CONTEXT BluetoothContext = &(DeviceContext->BluetoothContext);
    KIRQL oldIrql;
    KeAcquireSpinLock(&BluetoothContext->StateLock, &oldIrql);
    BluetoothSetDisconnectedLocked(BluetoothContext, FALSE);
    KeReleaseSpinLock(&BluetoothContext->StateLock, oldIrql);

    BluetoothQueueDisconnectCleanup(DeviceContext);
    KeSetEvent(&BluetoothContext->OpenIdle, IO_NO_INCREMENT, FALSE); // must be last
}

VOID ControlChannelCompletion(_In_ WDFREQUEST Request, _In_ WDFIOTARGET IoTarget, _In_ PWDF_REQUEST_COMPLETION_PARAMS Params, _In_ WDFCONTEXT Context)
{
    NTSTATUS Status = Params->IoStatus.Status;
    PDEVICE_CONTEXT DeviceContext = GetDeviceContext(WdfIoTargetGetDevice(IoTarget));
    PBLUETOOTH_DEVICE_CONTEXT BluetoothContext = &(DeviceContext->BluetoothContext);
    L2CAP_CHANNEL_HANDLE Handle = ((struct _BRB_L2CA_OPEN_CHANNEL*)Context)->ChannelHandle;

    TraceStatus("Control Channel Open Result", Status);
    CleanUpCompletedRequest(Request, IoTarget, Context);

    if (NT_SUCCESS(Status))
    {
        KIRQL oldIrql;
        KeAcquireSpinLock(&BluetoothContext->StateLock, &oldIrql);
        BluetoothContext->ControlChannelHandle = Handle;
        BOOLEAN Abort = BluetoothContext->RemoteDisconnected || BluetoothContext->Stopping;
        KeReleaseSpinLock(&BluetoothContext->StateLock, oldIrql);

        if (!Abort && NT_SUCCESS(OpenChannel(DeviceContext, NULL, 0x13, L2CAPCallback, InterruptChannelCompletion)))
        {
            return;
        }
    }

    BluetoothFailOpen(DeviceContext);
}

VOID InterruptChannelCompletion(_In_ WDFREQUEST Request, _In_ WDFIOTARGET IoTarget, _In_ PWDF_REQUEST_COMPLETION_PARAMS Params, _In_ WDFCONTEXT Context)
{
    NTSTATUS Status = Params->IoStatus.Status;
    PDEVICE_CONTEXT DeviceContext = GetDeviceContext(WdfIoTargetGetDevice(IoTarget));
    PBLUETOOTH_DEVICE_CONTEXT BluetoothContext = &(DeviceContext->BluetoothContext);
    L2CAP_CHANNEL_HANDLE Handle = ((struct _BRB_L2CA_OPEN_CHANNEL*)Context)->ChannelHandle;

    TraceStatus("Interrupt Channel Open Result", Status);
    CleanUpCompletedRequest(Request, IoTarget, Context);

    if (!NT_SUCCESS(Status))
    {
        BluetoothFailOpen(DeviceContext);
        return;
    }

    LARGE_INTEGER nowTime;
    KeQuerySystemTime(&nowTime);

    KIRQL oldIrql;
    KeAcquireSpinLock(&BluetoothContext->StateLock, &oldIrql);
    BluetoothContext->InterruptChannelHandle = Handle;
    BOOLEAN Abort = BluetoothContext->RemoteDisconnected || BluetoothContext->Stopping;
    if (!Abort)
    {
        BluetoothContext->ConnectedSince = nowTime;
        BluetoothContext->ConnectionState = WiimoteStateConnected;
    }
    KeReleaseSpinLock(&BluetoothContext->StateLock, oldIrql);

    if (Abort)
    {
        BluetoothFailOpen(DeviceContext);
        return;
    }

    Trace("L2CAP Channels established. Starting reader & Wiimote initialization...");
    BluetoothStartContiniousReader(DeviceContext);
    WiimoteStart(DeviceContext);
    KeSetEvent(&BluetoothContext->OpenIdle, IO_NO_INCREMENT, FALSE); // must be last
}

NTSTATUS BluetoothOpenChannels(_In_ PDEVICE_CONTEXT DeviceContext)
{
    return OpenChannel(DeviceContext, NULL, 0x11, L2CAPCallback, ControlChannelCompletion);
}

NTSTATUS CloseChannel(_In_ PDEVICE_CONTEXT DeviceContext, _In_ L2CAP_CHANNEL_HANDLE ChannelHandle)
{
    PBLUETOOTH_DEVICE_CONTEXT BluetoothContext = &(DeviceContext->BluetoothContext);
    if (ChannelHandle == NULL) return STATUS_SUCCESS;

    struct _BRB_L2CA_CLOSE_CHANNEL* BRBCloseChannel = (struct _BRB_L2CA_CLOSE_CHANNEL*)BluetoothContext->ProfileDriverInterface.BthAllocateBrb(BRB_L2CA_CLOSE_CHANNEL, BLUETOOTH_POOL_TAG);
    if (BRBCloseChannel == NULL) return STATUS_INSUFFICIENT_RESOURCES;

    BRBCloseChannel->BtAddress = BluetoothContext->DeviceAddress;
    BRBCloseChannel->ChannelHandle = ChannelHandle;

    NTSTATUS Status = SendBRBSynchronous(DeviceContext, NULL, (struct _BRB*)BRBCloseChannel, FALSE);
    BluetoothContext->ProfileDriverInterface.BthFreeBrb((struct _BRB*)BRBCloseChannel);
    return Status;
}

static VOID BluetoothCloseChannelsLocked(_In_ PDEVICE_CONTEXT DeviceContext)
{
    PBLUETOOTH_DEVICE_CONTEXT BluetoothContext = &(DeviceContext->BluetoothContext);
    LARGE_INTEGER delay;
    KIRQL oldIrql;

    KeAcquireSpinLock(&BluetoothContext->StateLock, &oldIrql);
    L2CAP_CHANNEL_HANDLE intHandle = BluetoothContext->InterruptChannelHandle;
    L2CAP_CHANNEL_HANDLE ctrlHandle = BluetoothContext->ControlChannelHandle;
    BluetoothContext->InterruptChannelHandle = NULL;
    BluetoothContext->ControlChannelHandle = NULL;
    BluetoothContext->ConnectionState = WiimoteStateDisconnected;
    BluetoothContext->ConnectedSince.QuadPart = 0;
    KeReleaseSpinLock(&BluetoothContext->StateLock, oldIrql);

    // Handles are now hidden from new I/O; let I/O that already took one drain
    delay.QuadPart = -10000LL; // 1 ms
    for (ULONG spin = 0; spin < 500 && ReadAcquire(&BluetoothContext->ActiveIoCount) > 0; spin++)
    {
        KeDelayExecutionThread(KernelMode, FALSE, &delay);
    }

    // Close even after a remote disconnect: L2CAP requires it to release the channel
    if (intHandle != NULL) CloseChannel(DeviceContext, intHandle);
    if (ctrlHandle != NULL) CloseChannel(DeviceContext, ctrlHandle);

    // The pending read must be back before the channels can be reused or the device removed
    delay.QuadPart = -20000000LL; // 2 s
    if (KeWaitForSingleObject(&BluetoothContext->ReaderIdle, Executive, KernelMode, FALSE, &delay) == STATUS_TIMEOUT)
    {
        WdfRequestCancelSentRequest(BluetoothContext->ReaderRequest);
        KeWaitForSingleObject(&BluetoothContext->ReaderIdle, Executive, KernelMode, FALSE, NULL);
    }
}

NTSTATUS BluetoothCloseChannels(_In_ PDEVICE_CONTEXT DeviceContext)
{
    PBLUETOOTH_DEVICE_CONTEXT BluetoothContext = &(DeviceContext->BluetoothContext);
    WdfWaitLockAcquire(BluetoothContext->ChannelLock, NULL);
    BluetoothCloseChannelsLocked(DeviceContext);
    WdfWaitLockRelease(BluetoothContext->ChannelLock);
    return STATUS_SUCCESS;
}

NTSTATUS BluetoothTransferToDevice(_In_ PDEVICE_CONTEXT DeviceContext, _In_ WDFREQUEST Request, _In_ WDFMEMORY Memory, _In_ BOOLEAN Synchronous)
{
    PBLUETOOTH_DEVICE_CONTEXT BluetoothContext = &(DeviceContext->BluetoothContext);
    size_t BufferSize;

    L2CAP_CHANNEL_HANDLE targetChannel = NULL;
    KIRQL oldIrql;
    KeAcquireSpinLock(&BluetoothContext->StateLock, &oldIrql);
    if (BluetoothContext->ConnectionState == WiimoteStateConnected || BluetoothContext->ConnectionState == WiimoteStateConnecting)
    {
        if (BluetoothContext->ControlChannelHandle != NULL)
        {
            targetChannel = BluetoothContext->ControlChannelHandle;
        }
        else if (BluetoothContext->InterruptChannelHandle != NULL)
        {
            targetChannel = BluetoothContext->InterruptChannelHandle;
        }
    }
    if (targetChannel != NULL) InterlockedIncrement(&BluetoothContext->ActiveIoCount);
    KeReleaseSpinLock(&BluetoothContext->StateLock, oldIrql);

    if (targetChannel == NULL)
    {
        if (!Synchronous && Request != NULL) WdfObjectDelete(Request);
        return STATUS_INVALID_HANDLE;
    }

    struct _BRB_L2CA_ACL_TRANSFER* BRBTransfer = (struct _BRB_L2CA_ACL_TRANSFER*)BluetoothContext->ProfileDriverInterface.BthAllocateBrb(BRB_L2CA_ACL_TRANSFER, BLUETOOTH_POOL_TAG);
    if (BRBTransfer == NULL)
    {
        InterlockedDecrement(&BluetoothContext->ActiveIoCount);
        if (!Synchronous && Request != NULL) WdfObjectDelete(Request);
        return STATUS_INSUFFICIENT_RESOURCES;
    }

    BRBTransfer->BtAddress = BluetoothContext->DeviceAddress;
    BRBTransfer->ChannelHandle = targetChannel;
    BRBTransfer->TransferFlags = ACL_TRANSFER_DIRECTION_OUT;
    BRBTransfer->BufferMDL = NULL;
    BRBTransfer->Buffer = WdfMemoryGetBuffer(Memory, &BufferSize);
    BRBTransfer->BufferSize = (ULONG)BufferSize;

    NTSTATUS Status;
    if (Synchronous)
    {
        Status = SendBRBSynchronous(DeviceContext, Request, (struct _BRB*)BRBTransfer);
        BluetoothContext->ProfileDriverInterface.BthFreeBrb((struct _BRB*)BRBTransfer);
        InterlockedDecrement(&BluetoothContext->ActiveIoCount);
    }
    else
    {
        InterlockedIncrement(&BluetoothContext->PendingWrites);
        Status = SendBRB(DeviceContext, Request, (struct _BRB*)BRBTransfer, TransferToDeviceCompletion);
        if (!NT_SUCCESS(Status))
        {
            InterlockedDecrement(&BluetoothContext->PendingWrites);
            InterlockedDecrement(&BluetoothContext->ActiveIoCount);
            BluetoothContext->ProfileDriverInterface.BthFreeBrb((struct _BRB*)BRBTransfer);
        }
    }
    return Status;
}

VOID TransferToDeviceCompletion(_In_ WDFREQUEST Request, _In_ WDFIOTARGET IoTarget, _In_ PWDF_REQUEST_COMPLETION_PARAMS Params, _In_ WDFCONTEXT Context)
{
    PDEVICE_CONTEXT DeviceContext = GetDeviceContext(WdfIoTargetGetDevice(IoTarget));
    UNREFERENCED_PARAMETER(Params);
    InterlockedDecrement(&DeviceContext->BluetoothContext.PendingWrites);
    InterlockedDecrement(&DeviceContext->BluetoothContext.ActiveIoCount);
    CleanUpCompletedRequest(Request, IoTarget, Context);
}

// Runs at <= DISPATCH_LEVEL. Sends one read, or marks the reader stopped.
static VOID ReaderSubmit(_In_ PDEVICE_CONTEXT DeviceContext)
{
    PBLUETOOTH_DEVICE_CONTEXT BluetoothContext = &(DeviceContext->BluetoothContext);
    WDFREQUEST Request = BluetoothContext->ReaderRequest;
    struct _BRB_L2CA_ACL_TRANSFER* BRB = &BluetoothContext->ReaderBrb;
    L2CAP_CHANNEL_HANDLE intHandle = NULL;
    KIRQL oldIrql;

    KeAcquireSpinLock(&BluetoothContext->StateLock, &oldIrql);
    if (BluetoothContext->ConnectionState == WiimoteStateConnected)
    {
        intHandle = BluetoothContext->InterruptChannelHandle;
    }
    if (intHandle != NULL) InterlockedIncrement(&BluetoothContext->ActiveIoCount); // holds off close while we send
    KeReleaseSpinLock(&BluetoothContext->StateLock, oldIrql);

    if (intHandle == NULL)
    {
        KeSetEvent(&BluetoothContext->ReaderIdle, IO_NO_INCREMENT, FALSE);
        return;
    }

    WDF_REQUEST_REUSE_PARAMS Reuse;
    WDF_REQUEST_REUSE_PARAMS_INIT(&Reuse, WDF_REQUEST_REUSE_NO_FLAGS, STATUS_SUCCESS);
    NTSTATUS Status = WdfRequestReuse(Request, &Reuse);

    if (NT_SUCCESS(Status))
    {
        BluetoothContext->ProfileDriverInterface.BthReuseBrb((struct _BRB*)BRB, BRB_L2CA_ACL_TRANSFER);
        RtlZeroMemory(BluetoothContext->ReaderBuffer, sizeof(BluetoothContext->ReaderBuffer));
        BRB->BtAddress = BluetoothContext->DeviceAddress;
        BRB->ChannelHandle = intHandle;
        BRB->TransferFlags = ACL_TRANSFER_DIRECTION_IN | ACL_SHORT_TRANSFER_OK;
        BRB->BufferMDL = NULL;
        BRB->Buffer = BluetoothContext->ReaderBuffer;
        BRB->BufferSize = sizeof(BluetoothContext->ReaderBuffer);

        Status = WdfIoTargetFormatRequestForInternalIoctlOthers(DeviceContext->IoTarget, Request,
            IOCTL_INTERNAL_BTH_SUBMIT_BRB, BluetoothContext->ReaderMemory, NULL, NULL, NULL, NULL, NULL);
    }

    if (NT_SUCCESS(Status))
    {
        WdfRequestSetCompletionRoutine(Request, ReadFromDeviceCompletion, DeviceContext);
        if (!WdfRequestSend(Request, DeviceContext->IoTarget, WDF_NO_SEND_OPTIONS))
        {
            Status = WdfRequestGetStatus(Request);
        }
    }

    InterlockedDecrement(&BluetoothContext->ActiveIoCount);

    if (!NT_SUCCESS(Status))
    {
        TraceStatus("Read submit failed", Status);
        KeSetEvent(&BluetoothContext->ReaderIdle, IO_NO_INCREMENT, FALSE);
    }
}

VOID ReaderDpcRoutine(_In_ PKDPC Dpc, _In_opt_ PVOID Context, _In_opt_ PVOID Arg1, _In_opt_ PVOID Arg2)
{
    UNREFERENCED_PARAMETER(Dpc);
    UNREFERENCED_PARAMETER(Arg1);
    UNREFERENCED_PARAMETER(Arg2);
    if (Context != NULL) ReaderSubmit((PDEVICE_CONTEXT)Context);
}

VOID ReadFromDeviceCompletion(_In_ WDFREQUEST Request, _In_ WDFIOTARGET IoTarget, _In_ PWDF_REQUEST_COMPLETION_PARAMS Params, _In_ WDFCONTEXT Context)
{
    UNREFERENCED_PARAMETER(Request);
    UNREFERENCED_PARAMETER(IoTarget);
    NTSTATUS Status = Params->IoStatus.Status;
    PDEVICE_CONTEXT DeviceContext = (PDEVICE_CONTEXT)Context;
    PBLUETOOTH_DEVICE_CONTEXT BluetoothContext = &(DeviceContext->BluetoothContext);
    struct _BRB_L2CA_ACL_TRANSFER* BRB = &BluetoothContext->ReaderBrb;

    if (!NT_SUCCESS(Status))
    {
        TraceStatus("Continuous reader stopped", Status);

        KIRQL oldIrql;
        KeAcquireSpinLock(&BluetoothContext->StateLock, &oldIrql);
        BOOLEAN Dropped = (BluetoothContext->ConnectionState == WiimoteStateConnected);
        if (Dropped) BluetoothSetDisconnectedLocked(BluetoothContext, TRUE);
        KeReleaseSpinLock(&BluetoothContext->StateLock, oldIrql);

        if (Dropped) BluetoothQueueDisconnectCleanup(DeviceContext);
        KeSetEvent(&BluetoothContext->ReaderIdle, IO_NO_INCREMENT, FALSE); // must be last
        return;
    }

    (VOID)WiimoteProcessReport(DeviceContext, BluetoothContext->ReaderBuffer, BRB->BufferSize - BRB->RemainingBufferSize);

    // Resubmitting here would recurse whenever a read completes inline and can overflow the kernel stack
    KeInsertQueueDpc(&BluetoothContext->ReaderDpc, NULL, NULL);
}

NTSTATUS BluetoothStartContiniousReader(_In_ PDEVICE_CONTEXT DeviceContext)
{
    PBLUETOOTH_DEVICE_CONTEXT BluetoothContext = &(DeviceContext->BluetoothContext);
    Trace("StartContiniousReader");

    BluetoothContext->ProfileDriverInterface.BthInitializeBrb((struct _BRB*)&BluetoothContext->ReaderBrb, BRB_L2CA_ACL_TRANSFER);
    KeClearEvent(&BluetoothContext->ReaderIdle);
    ReaderSubmit(DeviceContext);
    return STATUS_SUCCESS;
}