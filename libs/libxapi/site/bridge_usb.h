/*
 * Portions Copyright (c) Microsoft Corporation - Xbox XDK.
 * Reworked / modified 2026 - Team Resurgent.
 * SPDX-License-Identifier: GPL-3.0-or-later
 * Team Resurgent's modifications are licensed GPL-3.0-or-later (see LICENSE.md);
 * original Microsoft-authored portions remain (c) Microsoft Corporation.
 */

#pragma once
#define RXDK_USB_BRIDGE_H

/* USB driver slices run in the kernel runtime. */
#ifndef NTOS_KERNEL_RUNTIME
#define NTOS_KERNEL_RUNTIME 1
#endif



/*
 * Force-included bridge header for the libxapi USB slices (ohcd, usbd, hub, mu,
 * xid).
 *
 * The ntos headers mark kernel entry points DECLSPEC_IMPORT when building as a
 * user-mode driver (!_NTSYSTEM_). libxapi links xboxkrnl.lib directly, so
 * RXDK_USB_LINK clears NTKERNELAPI in ntosdef.h.
 *
 * With RXDK_USB_LINK set, kernel DATA imports go through kernel_import_ptrs.h
 * (the struct-in-IAT fix).
 */

#define RXDK_USB_LINK 1

/*
 * lld-link does not guarantee a contiguous .XPP$Class* table the way MS LINK
 * does; walk an explicit class-driver list in usbd.cpp instead.
 */
#define RXDK_USB_CLASS_TABLE 1

/* Set to 1 only when debugging USB init on kit (verbose DbgPrint). */
#define RXDK_USB_TRACE 0

#if RXDK_USB_TRACE
#ifdef __cplusplus
extern "C" {
#endif
unsigned long DbgPrint(const char *Format, ...);
#ifdef __cplusplus
}
#endif
#define RXDK_USB_TRACE_MSG(msg) DbgPrint("rxdk-usb: " msg "\n")
#define RXDK_USB_TRACE_MSG1(msg, a) DbgPrint("rxdk-usb: " msg "\n", (a))
#define RXDK_USB_TRACE_MSG2(msg, a, b) DbgPrint("rxdk-usb: " msg "\n", (a), (b))
#else
#define RXDK_USB_TRACE_MSG(msg) ((void)0)
#define RXDK_USB_TRACE_MSG1(msg, a) ((void)0)
#define RXDK_USB_TRACE_MSG2(msg, a, b) ((void)0)
#endif

/*
 * One DbgPrint line per enumeration step and device (descriptors, interfaces,
 * which driver took it, why it was refused). Off in the shipped libraries; a
 * build passes -DRXDK_USB_ENUM_TRACE=1 to see why a USB device is not picked up.
 * The argument is a parenthesised DbgPrint argument list, used where ntos.h is in.
 */
#ifndef RXDK_USB_ENUM_TRACE
#define RXDK_USB_ENUM_TRACE 0
#endif
#if RXDK_USB_ENUM_TRACE
/*
 * RxdkUsbTrace (usb/xid/xid.cpp) prints the line with DbgPrint and keeps it in
 * a ring buffer a title drains with RxdkUsbTraceRead, so a retail console (no
 * debug output) can save the trace to a file.
 */
#ifdef __cplusplus
extern "C" {
#endif
void __cdecl RxdkUsbTrace(const char *Format, ...);
unsigned long __cdecl RxdkUsbTraceRead(char *Buffer, unsigned long Size);
#ifdef __cplusplus
}
#endif
#define USB_ENUM_TRACE(args) RxdkUsbTrace args
#else
#define USB_ENUM_TRACE(args) ((void)0)
#endif

#ifdef DECLSPEC_IMPORT
#undef DECLSPEC_IMPORT
#endif
#define DECLSPEC_IMPORT

#ifdef NTKERNELAPI
#undef NTKERNELAPI
#endif
#define NTKERNELAPI

#ifdef NTHALAPI
#undef NTHALAPI
#endif
#define NTHALAPI

/*
 * xboxkrnl NTAPI entry points use x86 __stdcall. Vendor USB sources spell that
 * explicitly on kernel callbacks (ISR/DPC/HAL); do not rely on empty NTAPI/__attribute__((__stdcall__))
 * from windef.h — see build/generated/xapi_site.h (libxapi) / xapi_title_site.h.
 */

#ifndef InitializeListHead
#define InitializeListHead(ListHead) ((ListHead)->Flink = (ListHead)->Blink = (ListHead))
#endif

#include <string.h>
#ifndef RtlCopyMemory
#define RtlCopyMemory(Destination, Source, Length) memcpy((Destination), (Source), (Length))
#endif
#ifndef RtlZeroMemory
#define RtlZeroMemory(Destination, Length) memset((Destination), 0, (Length))
#endif

