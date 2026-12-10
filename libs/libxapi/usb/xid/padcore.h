/*
 * Copyright (c) 2026 Team Resurgent.
 * SPDX-License-Identifier: GPL-3.0-or-later
 */

/*
 * Foreign USB pads: the protocol knowledge, kept free of the USB stack so the
 * XID driver (libxapi) and a debug-extension backend for retail titles can share
 * it. Each pad kind maps its own input report onto an Xbox gamepad state and
 * builds its own output reports from Xbox rumble values.
 *
 * Button layout is positional: the button where Xbox A sits is A. On a
 * DualShock 4 that is cross = A, circle = B, square = X, triangle = Y,
 * L1 = White, R1 = Black, L2/R2 = the triggers, Options = Start,
 * Share or a touchpad click = Back, L3/R3 = the thumb buttons. On an Xbox One
 * pad LB = White, RB = Black, Menu = Start, View = Back. On a Steam Controller
 * LB = White, RB = Black, the stick is the left stick, the right trackpad the
 * right stick, the left trackpad's four clicks the d-pad, the stick click the
 * left thumb button and a right trackpad click the right thumb button.
 */

#pragma once

#ifdef __cplusplus
extern "C" {
#endif

#define RXDK_PAD_NONE           0
#define RXDK_PAD_DUALSHOCK4     1   // Sony DualShock 4 and pads reporting its IDs (HID)
#define RXDK_PAD_XBOXONE        2   // Xbox One pads (GIP, interface class FF/47/D0)
#define RXDK_PAD_XBOXONE_S      3   // Xbox One S / Elite 2 / Series pads: GIP with one more start-up packet
#define RXDK_PAD_SHIELD         4   // NVIDIA Shield controller (2017, 0955:7214), HID
#define RXDK_PAD_SWITCH_PRO     5   // Nintendo Switch Pro Controller (057e:2009), HID
#define RXDK_PAD_DUALSENSE      6   // Sony DualSense (054c:0ce6) and DualSense Edge (054c:0df2), HID
#define RXDK_PAD_CAPTURE        7   // trace builds only: any other HID or vendor pad, opened to log its reports
#define RXDK_PAD_SWITCH_HID     8   // wired Switch pads with the plain HID report (HORI, PowerA, PDP)
#define RXDK_PAD_STEAM          9   // Valve Steam Controller by cable (28de:1102), HID
#define RXDK_PAD_STEAM_DONGLE   10  // Valve Steam Controller through its wireless dongle (28de:1142), HID
#define RXDK_PAD_XBOX360        11  // wired Xbox 360 pads and their clones (interface class FF/5D/01)
#define RXDK_PAD_JOYCON_GRIP    12  // Joy-Cons in Nintendo's charging grip (057e:200e): the Pro Controller's protocol
#define RXDK_PAD_KIND_LIMIT     16  // kinds fit 4 bits

#define RXDK_PAD_MAX_INPUT      64  // largest input report of any kind
#define RXDK_PAD_MAX_OUTPUT     64  // largest output report of any kind (DualSense: 63)

// The layout of XINPUT_GAMEPAD (xid.cpp checks the size).
#pragma pack(push, 1)
typedef struct _RXDK_PAD_GAMEPAD
{
    unsigned short  wButtons;
    unsigned char   bAnalogButtons[8];
    short           sThumbLX;
    short           sThumbLY;
    short           sThumbRX;
    short           sThumbRY;
} RXDK_PAD_GAMEPAD;
#pragma pack(pop)

// What a pad told the host about itself, kept per open pad (zeroed at open):
// the Switch Pro Controller's factory stick calibration, per axis (left X,
// left Y, right X, right Y) the centre and how far it reaches either side.
typedef struct _RXDK_PAD_STATE
{
    unsigned short  StickCentre[4];
    unsigned short  StickBelow[4];
    unsigned short  StickAbove[4];
    unsigned char   Calibrated;     // bit 0 left stick, bit 1 right stick
    unsigned short  GipChunkTotal;  // length of the chunked GIP message coming in
} RXDK_PAD_STATE;

// Pad kind for a USB vendor/product ID and the interface's class triple,
// RXDK_PAD_NONE if not a known pad.
unsigned RxdkPadIdentify(unsigned short VendorId, unsigned short ProductId,
                         unsigned char InterfaceClass, unsigned char InterfaceSubClass,
                         unsigned char InterfaceProtocol);

// Whether this interface of a known pad is the one to open. A Steam
// Controller dongle has a pad interface per controller it can pair (1 to 4):
// only the first is opened.
int RxdkPadTakesInterface(unsigned Kind, unsigned char InterfaceNumber);

// Short name for traces.
const char *RxdkPadName(unsigned Kind);

// Whether the pad is a HID device (gets the HID set-up at enumeration: report
// descriptor read, SET_IDLE), and whether its output reports go out on its
// interrupt-OUT endpoint (otherwise with HID SET_REPORT on the control pipe).
int RxdkPadIsHid(unsigned Kind);
int RxdkPadUsesInterruptOut(unsigned Kind);
// Whether the pad's output reports, sent with SET_REPORT, are feature reports
// (report type 3: a Steam Controller's commands) rather than output reports (2).
int RxdkPadOutputIsFeature(unsigned Kind);
// Whether the pad sends something soon after its start-up packets even when
// nothing is pressed (a GIP pad does; a HID pad may stay quiet until a
// control changes), so that silence means it needs waking.
int RxdkPadTalksWhenIdle(unsigned Kind);
// Start-up pacing. A pad that answers its start-up packets (the Switch Pro
// Controller) drops a packet that comes before the answer to the last one, and
// takes from 20 to 250 ms to answer, so a fixed gap is not enough: the host
// sends a packet, waits for its answer (RxdkPadInitReplied) or a timeout, and
// on a timeout sends it again, up to RXDK_PAD_INIT_TRIES times in all.
//
//   RxdkPadInitSettle: milliseconds to wait before the first start-up packet
//     (a pad opened as soon as it is plugged in is still starting).
//   RxdkPadInitWait: after a start-up packet went out, milliseconds to wait
//     before the next (0: send it at once). If Await->Id is set, the wait ends
//     early when the answer comes; when it does not come, the packet is sent
//     again (Await->Tries counts the timeouts; the caller keeps it and clears
//     it when an answer comes or it gives up on the packet).
//   RxdkPadInitReplied: whether an input report is the awaited answer.
typedef struct _RXDK_PAD_AWAIT
{
    unsigned char Id;       // report ID of the answer (0: none awaited)
    unsigned char Value;    // what tells it apart (Switch: the command or subcommand)
    unsigned char Tries;    // timeouts of this packet so far (kept by the caller)
} RXDK_PAD_AWAIT;
#define RXDK_PAD_INIT_TRIES 3
unsigned RxdkPadInitSettle(unsigned Kind);
unsigned RxdkPadInitWait(unsigned Kind, const unsigned char *Packet, unsigned Length, RXDK_PAD_AWAIT *Await);
int RxdkPadInitReplied(unsigned Kind, const RXDK_PAD_AWAIT *Await, const unsigned char *Report, unsigned Length);

// Takes what it needs from an input report that is the pad's answer to the
// host (the Switch Pro Controller's calibration, read at start-up).
void RxdkPadTakeReply(unsigned Kind, const unsigned char *Report, unsigned Length, RXDK_PAD_STATE *State);

// Translates one input report. Returns 0 if the report is not a pad state
// (another report or packet type, too short); Gamepad is then left as it was.
int RxdkPadTranslateInput(unsigned Kind, const unsigned char *Report, unsigned Length,
                          const RXDK_PAD_STATE *State, RXDK_PAD_GAMEPAD *Gamepad);

// Whether an input report says the pad (re)started and needs its start-up
// packets again (a GIP pad's announce message).
int RxdkPadIsRestart(unsigned Kind, const unsigned char *Report, unsigned Length);
// The start-up packet a restart's round begins with (RxdkPadBuildInit's Index).
unsigned RxdkPadRestartIndex(unsigned Kind);

// Output reports. Sequence is the pad's packet counter (start it at 0 when the
// pad is opened); the builders advance it where the protocol numbers packets.
// ReportId is the HID report ID for SET_REPORT (0 for non-HID pads). They
// return the length, 0 if there is nothing (more) to send or Buffer is too small.
//
// Start-up packets, sent in order Index = 0, 1, ... until one returns 0, when
// the pad is opened. Port (0-3) picks the light bar colour where there is one.
unsigned RxdkPadBuildInit(unsigned Kind, unsigned Index, unsigned Port, unsigned char *Sequence,
                          unsigned char *Buffer, unsigned BufferSize, unsigned char *ReportId);

// The acknowledgement an input report asks for (a GIP message flagged for
// one, such as the Xbox button), or 0 if it asks for none.
unsigned RxdkPadBuildAck(unsigned Kind, const unsigned char *Report, unsigned Length, RXDK_PAD_STATE *State,
                         unsigned char *Buffer, unsigned BufferSize, unsigned char *ReportId);

// A packet that makes the pad restart as if it had been plugged in again (it
// drops off the bus and comes back), for a pad that ignores its start-up
// packets. 0 if the pad has none.
unsigned RxdkPadBuildReset(unsigned Kind, unsigned char *Sequence,
                           unsigned char *Buffer, unsigned BufferSize, unsigned char *ReportId);

// The rumble report (XINPUT_RUMBLE: left is the large low-frequency motor,
// right the small one).
unsigned RxdkPadBuildOutput(unsigned Kind, unsigned Port, unsigned char *Sequence,
                            unsigned short LeftMotor, unsigned short RightMotor,
                            unsigned char *Buffer, unsigned BufferSize,
                            unsigned char *ReportId);

// Milliseconds after which a pad's rumble must be sent again while it is not
// zero, or 0 if it keeps going until changed. A Steam Controller's haptic
// pulses cannot be stopped once started, so each lasts a little longer than
// this and is sent again until the rumble goes to zero.
unsigned RxdkPadOutputRefreshMs(unsigned Kind);

// Joy-Cons in the charging grip (RXDK_PAD_JOYCON_GRIP): each Joy-Con is its own
// interface and sends its own full report, the other one's buttons and stick at
// zero. One pad from the last report of each (B may be 0: one Joy-Con), each
// stick by its own Joy-Con's calibration. Nonzero when Gamepad was filled.
int RxdkPadMergeInput(unsigned Kind, const unsigned char *A, const RXDK_PAD_STATE *StateA,
                      const unsigned char *B, const RXDK_PAD_STATE *StateB, RXDK_PAD_GAMEPAD *Gamepad);
#define RXDK_PAD_MERGE_REPORT   12  // bytes of the report RxdkPadMergeInput reads

// Either part may be 0 bytes (a Steam Controller's trackpad whose motor is at
// zero): send the other. Both 0 for a pad with RxdkPadOutputRefreshMs means
// nothing need be sent: the rumble runs out by itself.
// A second packet to send after RxdkPadBuildOutput's, for a pad that takes its
// rumble in two (a Steam Controller: one per trackpad). 0 for the others.
unsigned RxdkPadBuildOutputSecond(unsigned Kind, unsigned short LeftMotor, unsigned short RightMotor,
                                  unsigned char *Buffer, unsigned BufferSize, unsigned char *ReportId);

#ifdef __cplusplus
}
#endif
