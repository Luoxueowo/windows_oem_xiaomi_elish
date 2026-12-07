/*++

Module Name:

    device.h

Abstract:

    This file contains the device definitions.

Environment:

    Kernel-mode Driver Framework

--*/

EXTERN_C_START

typedef struct _DEVICE_CONTEXT
{
    BOOLEAN IsCommandInterface;
    BOOLEAN IsNotifyInterface;
    LONG InD0;
    LONG InReadPending;
    USBD_PIPE_HANDLE OutPipeHandle;
    USBD_PIPE_HANDLE InPipeHandle;
    WDFTIMER KeepAliveTimer;
    WDFWORKITEM KeepAliveWorkItem;
    WDFREQUEST InReadRequest;
    WDFMEMORY InUrbMemory;
    URB InReadUrb;
    UCHAR InReadBuffer[64];
    UCHAR QueryBuffer[32];
} DEVICE_CONTEXT, *PDEVICE_CONTEXT;

WDF_DECLARE_CONTEXT_TYPE_WITH_NAME(DEVICE_CONTEXT, DeviceGetContext)

NTSTATUS
ElishKeyboardCreateDevice(
    _Inout_ PWDFDEVICE_INIT DeviceInit
    );

EVT_WDF_DEVICE_D0_ENTRY ElishKeyboardEvtDeviceD0Entry;
EVT_WDF_DEVICE_D0_EXIT ElishKeyboardEvtDeviceD0Exit;
EVT_WDF_TIMER ElishKeyboardKeepAliveTimer;
EVT_WDF_WORKITEM ElishKeyboardKeepAliveWorkItem;
EVT_WDF_REQUEST_COMPLETION_ROUTINE ElishInReadCompletion;
EVT_WDF_REQUEST_COMPLETION_ROUTINE OnRequestCompletionRoutine;
EVT_WDF_IO_QUEUE_IO_INTERNAL_DEVICE_CONTROL OnInternalDeviceControl;

EXTERN_C_END
