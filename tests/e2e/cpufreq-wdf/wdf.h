/* SPDX-License-Identifier: MIT */
#pragma once
#include "ntddk.h"
typedef void *WDFDEVICE, *WDFDRIVER, *WDFQUEUE, *WDFWAITLOCK;
typedef struct
{
    ULONG characteristics;
    bool secure;
} WDFDEVICE_INIT, *PWDFDEVICE_INIT;
typedef struct
{
    CM_PARTIAL_RESOURCE_DESCRIPTOR d[4];
    ULONG count;
} *WDFCMRESLIST;
typedef struct
{
    unsigned char data[1024];
    size_t input, output, information;
    NTSTATUS status;
} *WDFREQUEST;
typedef int WDF_POWER_DEVICE_STATE;
typedef NTSTATUS EVT_WDF_DRIVER_DEVICE_ADD(WDFDRIVER, PWDFDEVICE_INIT);
typedef NTSTATUS EVT_WDF_DEVICE_PREPARE_HARDWARE(WDFDEVICE, WDFCMRESLIST, WDFCMRESLIST);
typedef NTSTATUS EVT_WDF_DEVICE_RELEASE_HARDWARE(WDFDEVICE, WDFCMRESLIST);
typedef NTSTATUS EVT_WDF_DEVICE_D0_ENTRY(WDFDEVICE, WDF_POWER_DEVICE_STATE);
typedef NTSTATUS EVT_WDF_DEVICE_D0_EXIT(WDFDEVICE, WDF_POWER_DEVICE_STATE);
typedef VOID EVT_WDF_IO_QUEUE_IO_DEVICE_CONTROL(WDFQUEUE, WDFREQUEST, SIZE_T, SIZE_T, ULONG);
typedef struct
{
    int ExecutionLevel;
    WDFDEVICE ParentObject;
} WDF_OBJECT_ATTRIBUTES;
typedef struct
{
    EVT_WDF_DRIVER_DEVICE_ADD *add;
} WDF_DRIVER_CONFIG;
typedef struct
{
    EVT_WDF_DEVICE_PREPARE_HARDWARE *EvtDevicePrepareHardware;
    EVT_WDF_DEVICE_RELEASE_HARDWARE *EvtDeviceReleaseHardware;
    EVT_WDF_DEVICE_D0_ENTRY *EvtDeviceD0Entry;
    EVT_WDF_DEVICE_D0_EXIT *EvtDeviceD0Exit;
} WDF_PNPPOWER_EVENT_CALLBACKS;
typedef struct
{
    int dispatch;
    EVT_WDF_IO_QUEUE_IO_DEVICE_CONTROL *EvtIoDeviceControl;
} WDF_IO_QUEUE_CONFIG;
#define WDF_NO_OBJECT_ATTRIBUTES NULL
#define WDF_NO_HANDLE NULL
#define WdfExecutionLevelPassive 1
#define WdfIoQueueDispatchSequential 1
#define WDF_DECLARE_CONTEXT_TYPE_WITH_NAME(t, n)                                                             \
    static t *n(WDFDEVICE d)                                                                                 \
    {                                                                                                        \
        return (t *)d;                                                                                       \
    }
#define WDF_DRIVER_CONFIG_INIT(c, f) ((c)->add = (f))
#define WDF_OBJECT_ATTRIBUTES_INIT(c) memset((c), 0, sizeof(*(c)))
#define WDF_OBJECT_ATTRIBUTES_INIT_CONTEXT_TYPE(c, t) WDF_OBJECT_ATTRIBUTES_INIT(c)
#define WDF_PNPPOWER_EVENT_CALLBACKS_INIT(c) memset((c), 0, sizeof(*(c)))
#define WDF_IO_QUEUE_CONFIG_INIT_DEFAULT_QUEUE(c, d) (memset((c), 0, sizeof(*(c))), (c)->dispatch = (d))
NTSTATUS WdfDriverCreate(PDRIVER_OBJECT, PUNICODE_STRING, void *, WDF_DRIVER_CONFIG *, void *);
VOID WdfDeviceInitSetCharacteristics(PWDFDEVICE_INIT, ULONG, BOOLEAN);
NTSTATUS WdfDeviceInitAssignSDDLString(PWDFDEVICE_INIT, const UNICODE_STRING *);
VOID WdfDeviceInitSetPnpPowerEventCallbacks(PWDFDEVICE_INIT, WDF_PNPPOWER_EVENT_CALLBACKS *);
NTSTATUS WdfDeviceCreate(PWDFDEVICE_INIT *, WDF_OBJECT_ATTRIBUTES *, WDFDEVICE *);
NTSTATUS WdfWaitLockCreate(WDF_OBJECT_ATTRIBUTES *, WDFWAITLOCK *);
NTSTATUS WdfWaitLockAcquire(WDFWAITLOCK, void *);
VOID WdfWaitLockRelease(WDFWAITLOCK);
NTSTATUS WdfDeviceCreateDeviceInterface(WDFDEVICE, const GUID *, void *);
NTSTATUS WdfIoQueueCreate(WDFDEVICE, WDF_IO_QUEUE_CONFIG *, void *, void *);
ULONG WdfCmResourceListGetCount(WDFCMRESLIST);
PCM_PARTIAL_RESOURCE_DESCRIPTOR WdfCmResourceListGetDescriptor(WDFCMRESLIST, ULONG);
WDFDEVICE WdfIoQueueGetDevice(WDFQUEUE);
NTSTATUS WdfRequestRetrieveInputBuffer(WDFREQUEST, SIZE_T, PVOID *, SIZE_T *);
NTSTATUS WdfRequestRetrieveOutputBuffer(WDFREQUEST, SIZE_T, PVOID *, SIZE_T *);
VOID WdfRequestCompleteWithInformation(WDFREQUEST, NTSTATUS, SIZE_T);
