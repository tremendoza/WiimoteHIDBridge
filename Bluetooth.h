/*
Filename: Bluetooth.h
Abstract: Declares Bluetooth structures, constants, and function prototypes.
          Manages connection state based on hardware MAC Bluetooth state without background timers.
*/

#pragma once

#include <ntddk.h>
#include <wdf.h>
#include <bthdef.h>
#include <bthguid.h>
#include <bthddi.h>
#include <bthioctl.h>

#ifndef BDIF_CONNECTED
#define BDIF_CONNECTED 0x00000010
#endif

#ifndef BTH_DEVICE_CONNECTED
#define BTH_DEVICE_CONNECTED BDIF_CONNECTED
#endif

#define BLUETOOTH_POOL_TAG 'BthW'
#define BLUETOOTH_ADDRESS_STRING_SIZE 13
// PATCH: lowered from 5s to 1s so a wedged BRB never stalls both channels for 10s
#define SYNCHRONOUS_CALL_TIMEOUT WDF_REL_TIMEOUT_IN_SEC(1)
#define WIIMOTE_READ_BUFFER_SIZE 50

typedef enum _WIIMOTE_CONN_STATE {
    WiimoteStateDisconnected = 0,
    WiimoteStateConnecting,
    WiimoteStateConnected
} WIIMOTE_CONN_STATE;

typedef struct _BLUETOOTH_DEVICE_CONTEXT {
    BTH_PROFILE_DRIVER_INTERFACE ProfileDriverInterface;
    BTH_ADDR DeviceAddress;
    WCHAR DeviceAddressStringBuffer[BLUETOOTH_ADDRESS_STRING_SIZE];
    UNICODE_STRING DeviceAddressString;
    WCHAR DeviceNameStringBuffer[BTH_MAX_NAME_SIZE];
    UNICODE_STRING DeviceNameString;
    L2CAP_CHANNEL_HANDLE ControlChannelHandle;
    L2CAP_CHANNEL_HANDLE InterruptChannelHandle;

    // --- State Management ---
    KSPIN_LOCK StateLock;              // PATCH: synchronizes ConnectionState, handles, and ConnectedSince
    BOOLEAN RemoteDisconnected;        // PATCH: set on IndicationRemoteDisconnect / read drop so close skips slow BRB
    BOOLEAN DisconnectCleanupQueued;   // PATCH: serializes passive disconnect/reset cleanup
    LONG PendingWrites;                // async output reports not yet sent by the Bluetooth stack
    LONG ActiveIoCount;                // PATCH: tracks in-flight BRB requests against channel teardown
    WDFWORKITEM DisconnectWorkItem;    // PATCH: runs WiimoteReset/SignalDeviceIsGone at PASSIVE_LEVEL off DPC
    WIIMOTE_CONN_STATE ConnectionState;
    LARGE_INTEGER LastConnectAttemptTime;
    LARGE_INTEGER ConnectedSince;

    // --- Channel lifetime ---
    WDFWAITLOCK ChannelLock;           // serializes connect and close (PASSIVE_LEVEL only)
    KEVENT OpenIdle;                   // signaled when no channel-open sequence is pending
    KEVENT ReaderIdle;                 // signaled when the continuous reader is fully stopped
    BOOLEAN Stopping;                  // set while leaving D0; blocks new connections

    // --- Continuous reader, allocated once and reused ---
    WDFREQUEST ReaderRequest;
    WDFMEMORY ReaderMemory;            // wraps ReaderBrb
    struct _BRB_L2CA_ACL_TRANSFER ReaderBrb;
    UCHAR ReaderBuffer[WIIMOTE_READ_BUFFER_SIZE];
    KDPC ReaderDpc;                    // resubmits reads without recursing
} BLUETOOTH_DEVICE_CONTEXT, * PBLUETOOTH_DEVICE_CONTEXT;

struct _DEVICE_CONTEXT;

NTSTATUS GetVendorAndProductID(_In_ WDFIOTARGET IoTarget, _Out_ USHORT* VendorID, _Out_ USHORT* ProductID);
NTSTATUS BluetoothPrepare(_In_ struct _DEVICE_CONTEXT* DeviceContext);
BOOLEAN BluetoothIsDeviceConnected(_In_ struct _DEVICE_CONTEXT* DeviceContext);
NTSTATUS BluetoothCheckAndConnect(_In_ struct _DEVICE_CONTEXT* DeviceContext);
NTSTATUS BluetoothStartReconnectionLoop(_In_ struct _DEVICE_CONTEXT* DeviceContext);
VOID BluetoothStopReconnectionLoop(_In_ struct _DEVICE_CONTEXT* DeviceContext);
NTSTATUS BluetoothOpenChannels(_In_ struct _DEVICE_CONTEXT* DeviceContext);
NTSTATUS BluetoothCloseChannels(_In_ struct _DEVICE_CONTEXT* DeviceContext);
NTSTATUS BluetoothTransferToDevice(_In_ struct _DEVICE_CONTEXT* DeviceContext, _In_ WDFREQUEST Request, _In_ WDFMEMORY Memory, _In_ BOOLEAN Synchronous);
VOID BluetoothQueueDisconnectCleanup(_In_ struct _DEVICE_CONTEXT* DeviceContext);
NTSTATUS BluetoothStartContiniousReader(_In_ struct _DEVICE_CONTEXT* DeviceContext);
NTSTATUS BluetoothCreateRequestAndBuffer(_In_ WDFDEVICE Device, _In_ WDFIOTARGET IoTarget, _In_ SIZE_T BufferSize, _Outptr_ WDFREQUEST* Request, _Outptr_ WDFMEMORY* Memory, _Outptr_opt_result_buffer_(BufferSize) PVOID* Buffer);