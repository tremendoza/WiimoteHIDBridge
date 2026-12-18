#pragma once
/*
Filename: WiimoteInfo.h
Abstract: Shared between the WiimoteHIDBridge driver and the companion DLL.
          Place this file next to Shared.h (the driver includes it as "WiimoteInfo.h" and the DLL as
          "../WiimoteHIDBridge/WiimoteInfo.h").
*/
#pragma once

// Pure read: tells the caller which Wiimote this device is and when it connected.
// If you already use function code 0x8F0 for another IOCTL, pick a free number here.
#ifndef IOCTL_WIIMOTE_GET_INFO
#define IOCTL_WIIMOTE_GET_INFO CTL_CODE(FILE_DEVICE_UNKNOWN, 0x8F0, METHOD_BUFFERED, FILE_ANY_ACCESS)
#endif

#pragma pack(push, 8)
typedef struct _WIIMOTE_BRIDGE_INFO
{
    ULONG     Version;            // 1
    ULONG     Connected;          // non-zero while the Wiimote's L2CAP channels are open
    ULONGLONG BluetoothAddress;   // the Wiimote's Bluetooth address
    LONGLONG  ConnectedSince;     // system time (100 ns units) when the channels opened; 0 when not connected
} WIIMOTE_BRIDGE_INFO, * PWIIMOTE_BRIDGE_INFO;
#pragma pack(pop)