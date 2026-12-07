/*++

Module Name:

    driver.h

Abstract:

    This file contains the driver definitions for elish-keyboard.

Environment:

    Kernel-mode Driver Framework

--*/

#include <ntddk.h>
#include <wdf.h>
#include <initguid.h>
#include <hidport.h>
#include <usbioctl.h>
#include <usb.h>
#include <usbdlib.h>
#include <wdfusb.h>

#include "device.h"
#include "trace.h"

EXTERN_C_START

DRIVER_INITIALIZE DriverEntry;
EVT_WDF_DRIVER_DEVICE_ADD ElishKeyboardEvtDeviceAdd;
EVT_WDF_OBJECT_CONTEXT_CLEANUP ElishKeyboardEvtDriverContextCleanup;

EXTERN_C_END
