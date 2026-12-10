/*
 * Copyright (c) 2026 Team Resurgent.
 * SPDX-License-Identifier: GPL-3.0-or-later
 */

/*
 * Foreign USB pad protocols (see padcore.h).
 */

#include "padcore.h"

//  Says that this title's XID driver handles foreign pads itself. Tools that
//  add foreign-pad support to titles from outside (a debug-monitor extension
//  hooking the title's USB stack) look for it in the image and leave such a
//  title alone. Referenced by RxdkPadIdentify so the linker keeps it.
const char RxdkPadSupportMarker[] = "RXDK-XID-FOREIGN-PADS/1";

// XINPUT_GAMEPAD button bits and analog button indices.
#define PAD_DPAD_UP         0x0001
#define PAD_DPAD_DOWN       0x0002
#define PAD_DPAD_LEFT       0x0004
#define PAD_DPAD_RIGHT      0x0008
#define PAD_START           0x0010
#define PAD_BACK            0x0020
#define PAD_LEFT_THUMB      0x0040
#define PAD_RIGHT_THUMB     0x0080
#define PAD_A               0
#define PAD_B               1
#define PAD_X               2
#define PAD_Y               3
#define PAD_BLACK           4
#define PAD_WHITE           5
#define PAD_LEFT_TRIGGER    6
#define PAD_RIGHT_TRIGGER   7

//  An 8-bit axis (0 = left/up, 255 = right/down) to the full SHORT range.
//  Y is flipped: up is positive on the Xbox.
static short PadAxisX(unsigned char Value)
{
    return (short)((int)Value * 257 - 32768);
}
static short PadAxisY(unsigned char Value)
{
    return (short)(32767 - (int)Value * 257);
}

//  Hat switch value (0 = up, clockwise in eighths, 8 or more = centred).
static const unsigned short PadHat[8] = {
    PAD_DPAD_UP,
    PAD_DPAD_UP | PAD_DPAD_RIGHT,
    PAD_DPAD_RIGHT,
    PAD_DPAD_DOWN | PAD_DPAD_RIGHT,
    PAD_DPAD_DOWN,
    PAD_DPAD_DOWN | PAD_DPAD_LEFT,
    PAD_DPAD_LEFT,
    PAD_DPAD_UP | PAD_DPAD_LEFT,
};

//----------------------------------------------------------------------------
//  DualShock 4 (USB). Input report 0x01, 64 bytes:
//    [1..4] LX LY RX RY, [5] hat (low nibble), square 0x10 cross 0x20
//    circle 0x40 triangle 0x80, [6] L1 0x01 R1 0x02 L2 0x04 R2 0x08
//    Share 0x10 Options 0x20 L3 0x40 R3 0x80, [7] PS 0x01 touchpad 0x02,
//    [8] L2 analog, [9] R2 analog.
//  Output report 0x05, 32 bytes: [1] what to set (0x01 motors, 0x02 light
//  bar), [4] small motor, [5] large motor, [6..8] light bar RGB.
//----------------------------------------------------------------------------
#define DS4_INPUT_REPORT_ID     0x01
#define DS4_INPUT_MIN_LENGTH    10
#define DS4_OUTPUT_REPORT_ID    0x05
#define DS4_OUTPUT_LENGTH       32

//  Light bar per Xbox port, in the PlayStation player colours, kept dim.
static const unsigned char Ds4PortColour[4][3] = {
    {0x00, 0x00, 0x40},     // blue
    {0x40, 0x00, 0x00},     // red
    {0x00, 0x40, 0x00},     // green
    {0x40, 0x00, 0x20},     // pink
};

static int Ds4TranslateInput(const unsigned char *Report, unsigned Length, RXDK_PAD_GAMEPAD *Gamepad)
{
    unsigned short buttons = 0;
    unsigned char hat, face, shoulder;

    if(Length < DS4_INPUT_MIN_LENGTH || Report[0] != DS4_INPUT_REPORT_ID)
    {
        return 0;
    }
    hat = Report[5] & 0x0F;
    face = Report[5];
    shoulder = Report[6];

    if(hat < 8) buttons |= PadHat[hat];
    if(shoulder & 0x20) buttons |= PAD_START;
    if((shoulder & 0x10) || (Report[7] & 0x02)) buttons |= PAD_BACK;
    if(shoulder & 0x40) buttons |= PAD_LEFT_THUMB;
    if(shoulder & 0x80) buttons |= PAD_RIGHT_THUMB;
    Gamepad->wButtons = buttons;

    Gamepad->bAnalogButtons[PAD_A] = (face & 0x20) ? 0xFF : 0;
    Gamepad->bAnalogButtons[PAD_B] = (face & 0x40) ? 0xFF : 0;
    Gamepad->bAnalogButtons[PAD_X] = (face & 0x10) ? 0xFF : 0;
    Gamepad->bAnalogButtons[PAD_Y] = (face & 0x80) ? 0xFF : 0;
    Gamepad->bAnalogButtons[PAD_BLACK] = (shoulder & 0x02) ? 0xFF : 0;
    Gamepad->bAnalogButtons[PAD_WHITE] = (shoulder & 0x01) ? 0xFF : 0;
    Gamepad->bAnalogButtons[PAD_LEFT_TRIGGER] = Report[8];
    Gamepad->bAnalogButtons[PAD_RIGHT_TRIGGER] = Report[9];

    Gamepad->sThumbLX = PadAxisX(Report[1]);
    Gamepad->sThumbLY = PadAxisY(Report[2]);
    Gamepad->sThumbRX = PadAxisX(Report[3]);
    Gamepad->sThumbRY = PadAxisY(Report[4]);
    return 1;
}

static unsigned Ds4BuildOutput(unsigned Port, unsigned short LeftMotor, unsigned short RightMotor,
                               unsigned char *Buffer, unsigned BufferSize, unsigned char *ReportId)
{
    unsigned i;
    if(BufferSize < DS4_OUTPUT_LENGTH)
    {
        return 0;
    }
    for(i = 0; i < DS4_OUTPUT_LENGTH; i++)
    {
        Buffer[i] = 0;
    }
    Port &= 3;
    Buffer[0] = DS4_OUTPUT_REPORT_ID;
    Buffer[1] = 0x03;                       // motors and light bar
    Buffer[4] = (unsigned char)(RightMotor >> 8);
    Buffer[5] = (unsigned char)(LeftMotor >> 8);
    Buffer[6] = Ds4PortColour[Port][0];
    Buffer[7] = Ds4PortColour[Port][1];
    Buffer[8] = Ds4PortColour[Port][2];
    *ReportId = DS4_OUTPUT_REPORT_ID;
    return DS4_OUTPUT_LENGTH;
}

//----------------------------------------------------------------------------
//  DualSense (USB), as Linux's hid-playstation and SDL drive it. Input report
//  0x01, 64 bytes:
//    [1..4] LX LY RX RY, [5] L2 analog, [6] R2 analog, [7] counter,
//    [8] hat (low nibble), square 0x10 cross 0x20 circle 0x40 triangle 0x80,
//    [9] L1 0x01 R1 0x02 L2 0x04 R2 0x08 Create 0x10 Options 0x20 L3 0x40
//    R3 0x80, [10] PS 0x01 touchpad 0x02 mute 0x04.
//  Output report 0x02, 63 bytes (report ID, then):
//    [1] 0x01 rumble (DualShock 4 style) | 0x02 rumble instead of the audio
//    haptics, [2] 0x04 light bar | 0x10 player lights, [3] right (small)
//    motor, [4] left (large) motor, [39] 0x02 light bar setup,
//    [42] light bar setup (0x02: end the blue start-up glow),
//    [44] player lights (5 bits), [45..47] light bar RGB.
//----------------------------------------------------------------------------
#define DS5_INPUT_REPORT_ID     0x01
#define DS5_INPUT_MIN_LENGTH    11
#define DS5_OUTPUT_REPORT_ID    0x02
#define DS5_OUTPUT_LENGTH       63

//  Player lights per Xbox port, as the PS5 shows players 1-4.
static const unsigned char Ds5PlayerLights[4] = {0x04, 0x0A, 0x15, 0x1B};

static int Ds5TranslateInput(const unsigned char *Report, unsigned Length, RXDK_PAD_GAMEPAD *Gamepad)
{
    unsigned short buttons = 0;
    unsigned char hat, face, shoulder;

    if(Length < DS5_INPUT_MIN_LENGTH || Report[0] != DS5_INPUT_REPORT_ID)
    {
        return 0;
    }
    hat = Report[8] & 0x0F;
    face = Report[8];
    shoulder = Report[9];

    if(hat < 8) buttons |= PadHat[hat];
    if(shoulder & 0x20) buttons |= PAD_START;
    if((shoulder & 0x10) || (Report[10] & 0x02)) buttons |= PAD_BACK;
    if(shoulder & 0x40) buttons |= PAD_LEFT_THUMB;
    if(shoulder & 0x80) buttons |= PAD_RIGHT_THUMB;
    Gamepad->wButtons = buttons;

    Gamepad->bAnalogButtons[PAD_A] = (face & 0x20) ? 0xFF : 0;
    Gamepad->bAnalogButtons[PAD_B] = (face & 0x40) ? 0xFF : 0;
    Gamepad->bAnalogButtons[PAD_X] = (face & 0x10) ? 0xFF : 0;
    Gamepad->bAnalogButtons[PAD_Y] = (face & 0x80) ? 0xFF : 0;
    Gamepad->bAnalogButtons[PAD_BLACK] = (shoulder & 0x02) ? 0xFF : 0;
    Gamepad->bAnalogButtons[PAD_WHITE] = (shoulder & 0x01) ? 0xFF : 0;
    Gamepad->bAnalogButtons[PAD_LEFT_TRIGGER] = Report[5];
    Gamepad->bAnalogButtons[PAD_RIGHT_TRIGGER] = Report[6];

    Gamepad->sThumbLX = PadAxisX(Report[1]);
    Gamepad->sThumbLY = PadAxisY(Report[2]);
    Gamepad->sThumbRX = PadAxisX(Report[3]);
    Gamepad->sThumbRY = PadAxisY(Report[4]);
    return 1;
}

//  Setup: end the start-up glow so the light bar takes our colour.
static unsigned Ds5BuildOutput(unsigned Port, unsigned short LeftMotor, unsigned short RightMotor, int Setup,
                               unsigned char *Buffer, unsigned BufferSize, unsigned char *ReportId)
{
    unsigned i;
    if(BufferSize < DS5_OUTPUT_LENGTH)
    {
        return 0;
    }
    for(i = 0; i < DS5_OUTPUT_LENGTH; i++)
    {
        Buffer[i] = 0;
    }
    Port &= 3;
    Buffer[0] = DS5_OUTPUT_REPORT_ID;
    if(Setup)
    {
        Buffer[39] = 0x02;                  // light bar setup is valid
        Buffer[42] = 0x02;                  // end the start-up glow
    } else
    {
        Buffer[1] = 0x03;                   // rumble, in place of the audio haptics
        Buffer[2] = 0x14;                   // light bar and player lights
        Buffer[3] = (unsigned char)(RightMotor >> 8);
        Buffer[4] = (unsigned char)(LeftMotor >> 8);
        Buffer[44] = Ds5PlayerLights[Port];
        Buffer[45] = Ds4PortColour[Port][0];
        Buffer[46] = Ds4PortColour[Port][1];
        Buffer[47] = Ds4PortColour[Port][2];
    }
    *ReportId = DS5_OUTPUT_REPORT_ID;
    return DS5_OUTPUT_LENGTH;
}

//----------------------------------------------------------------------------
//  Wired Switch pads with the plain HID report (HORI, PowerA, PDP; the HORI
//  Pokken pad's layout), no report ID, 8 bytes:
//    [0] Y 0x01 B 0x02 A 0x04 X 0x08 L 0x10 R 0x20 ZL 0x40 ZR 0x80,
//    [1] - 0x01 + 0x02 LS 0x04 RS 0x08 Home 0x10 Capture 0x20,
//    [2] hat (0-7, 0x0F centred), [3..6] LX LY RX RY (down is larger).
//  No rumble. Face buttons by position, as for the Switch Pro Controller.
//----------------------------------------------------------------------------
#define SWITCH_HID_INPUT_LENGTH 7

static int SwitchHidTranslateInput(const unsigned char *Report, unsigned Length, RXDK_PAD_GAMEPAD *Gamepad)
{
    unsigned short buttons = 0;
    unsigned char face, shared, hat;

    if(Length < SWITCH_HID_INPUT_LENGTH)
    {
        return 0;
    }
    face = Report[0];
    shared = Report[1];
    hat = Report[2] & 0x0F;

    if(hat < 8) buttons |= PadHat[hat];
    if(shared & 0x02) buttons |= PAD_START;
    if(shared & 0x21) buttons |= PAD_BACK;      // - and Capture
    if(shared & 0x04) buttons |= PAD_LEFT_THUMB;
    if(shared & 0x08) buttons |= PAD_RIGHT_THUMB;
    Gamepad->wButtons = buttons;

    Gamepad->bAnalogButtons[PAD_A] = (face & 0x02) ? 0xFF : 0;     // B, bottom
    Gamepad->bAnalogButtons[PAD_B] = (face & 0x04) ? 0xFF : 0;     // A, right
    Gamepad->bAnalogButtons[PAD_X] = (face & 0x01) ? 0xFF : 0;     // Y, left
    Gamepad->bAnalogButtons[PAD_Y] = (face & 0x08) ? 0xFF : 0;     // X, top
    Gamepad->bAnalogButtons[PAD_WHITE] = (face & 0x10) ? 0xFF : 0; // L
    Gamepad->bAnalogButtons[PAD_BLACK] = (face & 0x20) ? 0xFF : 0; // R
    Gamepad->bAnalogButtons[PAD_LEFT_TRIGGER] = (face & 0x40) ? 0xFF : 0;      // ZL
    Gamepad->bAnalogButtons[PAD_RIGHT_TRIGGER] = (face & 0x80) ? 0xFF : 0;     // ZR

    Gamepad->sThumbLX = PadAxisX(Report[3]);
    Gamepad->sThumbLY = PadAxisY(Report[4]);
    Gamepad->sThumbRX = PadAxisX(Report[5]);
    Gamepad->sThumbRY = PadAxisY(Report[6]);
    return 1;
}

//----------------------------------------------------------------------------
//  NVIDIA Shield controller (2017, 0955:7214), USB HID. Input report 0x01,
//  33 bytes, from its report descriptor:
//    [2] hat (0-7, else centred), [3..4] buttons, low bit first: A B X Y LB
//    RB L3 R3 Start and three more, [5..8] Rx Ry (unused), [9..16] X Y Z Rz
//    (16 bits, 0-65535, centre 32768, down is positive): left stick X Y,
//    right stick Z Rz, [17] Home 0x01 Back 0x02 Search 0x04, [18] volume up
//    0x01 down 0x02 play/pause 0x08, [19..22] brake, accelerator (LT, RT,
//    16 bits).
//  Rumble: host command report 0x04, 33 bytes, sent with SET_REPORT:
//    [1] command 0x39 (haptics), [3] motors on, [4] left, [5] right.
//----------------------------------------------------------------------------
#define SHIELD_INPUT_REPORT_ID  0x01
#define SHIELD_INPUT_MIN_LENGTH 23
#define SHIELD_HOSTCMD_REPORT_ID 0x04
#define SHIELD_HOSTCMD_LENGTH   33
#define SHIELD_HOSTCMD_HAPTICS  0x39
#define SHIELD_HOSTCMD_USB_INIT 0x35

static unsigned short PadLe16(const unsigned char *p)
{
    return (unsigned short)(p[0] | (p[1] << 8));
}

static int ShieldTranslateInput(const unsigned char *Report, unsigned Length, RXDK_PAD_GAMEPAD *Gamepad)
{
    unsigned short buttons = 0, keys;
    unsigned char hat;

    if(Length < SHIELD_INPUT_MIN_LENGTH || Report[0] != SHIELD_INPUT_REPORT_ID)
    {
        return 0;
    }
    hat = Report[2];
    keys = PadLe16(Report + 3);

    if(hat < 8) buttons |= PadHat[hat];
    if((keys & 0x0100) || (Report[18] & 0x08)) buttons |= PAD_START;
    if(Report[17] & 0x02) buttons |= PAD_BACK;
    if(keys & 0x0040) buttons |= PAD_LEFT_THUMB;
    if(keys & 0x0080) buttons |= PAD_RIGHT_THUMB;
    Gamepad->wButtons = buttons;

    Gamepad->bAnalogButtons[PAD_A] = (keys & 0x0001) ? 0xFF : 0;
    Gamepad->bAnalogButtons[PAD_B] = (keys & 0x0002) ? 0xFF : 0;
    Gamepad->bAnalogButtons[PAD_X] = (keys & 0x0004) ? 0xFF : 0;
    Gamepad->bAnalogButtons[PAD_Y] = (keys & 0x0008) ? 0xFF : 0;
    Gamepad->bAnalogButtons[PAD_WHITE] = (keys & 0x0010) ? 0xFF : 0;
    Gamepad->bAnalogButtons[PAD_BLACK] = (keys & 0x0020) ? 0xFF : 0;
    Gamepad->bAnalogButtons[PAD_LEFT_TRIGGER] = (unsigned char)(PadLe16(Report + 19) >> 8);
    Gamepad->bAnalogButtons[PAD_RIGHT_TRIGGER] = (unsigned char)(PadLe16(Report + 21) >> 8);

    Gamepad->sThumbLX = (short)((int)PadLe16(Report + 9) - 32768);
    Gamepad->sThumbLY = (short)(32767 - (int)PadLe16(Report + 11));
    Gamepad->sThumbRX = (short)((int)PadLe16(Report + 13) - 32768);
    Gamepad->sThumbRY = (short)(32767 - (int)PadLe16(Report + 15));
    return 1;
}

static unsigned ShieldBuildOutput(unsigned short LeftMotor, unsigned short RightMotor,
                                  unsigned char *Buffer, unsigned BufferSize, unsigned char *ReportId)
{
    unsigned i;
    if(BufferSize < SHIELD_HOSTCMD_LENGTH)
    {
        return 0;
    }
    for(i = 0; i < SHIELD_HOSTCMD_LENGTH; i++)
    {
        Buffer[i] = 0;
    }
    Buffer[0] = SHIELD_HOSTCMD_REPORT_ID;
    Buffer[1] = SHIELD_HOSTCMD_HAPTICS;
    Buffer[3] = 1;      // always on: the pad stops on zero speeds, not on this
    Buffer[4] = (unsigned char)(LeftMotor >> 8);
    Buffer[5] = (unsigned char)(RightMotor >> 8);
    *ReportId = SHIELD_HOSTCMD_REPORT_ID;
    return SHIELD_HOSTCMD_LENGTH;
}

//----------------------------------------------------------------------------
//  Nintendo Switch Pro Controller (057e:2009), USB HID, interrupt IN and OUT.
//  It sends no input until the host shakes hands (output report 0x80:
//  0x02 handshake, 0x03 fast link, 0x02 again, 0x04 stay on USB) and asks
//  for the standard full report (report 0x01, subcommand 0x03, 0x30).
//  Report 0x01 is [1] packet counter (0-15), [2..9] rumble, [10] subcommand,
//  [11..] its data. Report 0x10 is the rumble alone.
//  Input report 0x30: [3] Y 0x01 X 0x02 B 0x04 A 0x08 R 0x40 ZR 0x80,
//    [4] - 0x01 + 0x02 RS 0x04 LS 0x08 Home 0x10 Capture 0x20,
//    [5] down 0x01 up 0x02 right 0x04 left 0x08 L 0x40 ZL 0x80,
//    [6..8] left stick, [9..11] right stick: two 12-bit values each (X, Y),
//    centre about 2048, up is larger.
//  The face buttons go by position: Nintendo's B (bottom) is the Xbox A.
//  Rumble, per grip (4 bytes: left grip, then right): the default
//  frequencies (320 Hz high band, 160 Hz low band) at amplitude code A
//  (0-100, even) are  00, 01 + 2A, 40, 40 + A/2;  A = 0 is silence.
//----------------------------------------------------------------------------
#define SWITCH_INPUT_REPORT_ID      0x30
#define SWITCH_INPUT_MIN_LENGTH     12
#define SWITCH_SUBCOMMAND_REPORT_ID 0x01
#define SWITCH_RUMBLE_REPORT_ID     0x10
#define SWITCH_USB_REPORT_ID        0x80
#define SWITCH_OUTPUT_LENGTH        16

#define SWITCH_REPLY_REPORT_ID      0x21

//  The Pro Controller and the Joy-Cons in the charging grip talk the same way.
static int IsSwitch(unsigned Kind)
{
    return RXDK_PAD_SWITCH_PRO == Kind || RXDK_PAD_JOYCON_GRIP == Kind;
}
#define SWITCH_SPI_READ             0x10
#define SWITCH_CAL_LEFT             0x603D  // factory calibration, 9 bytes per stick
#define SWITCH_CAL_RIGHT            0x6046

//  One axis, raw 12 bits, to the SHORT range: by the pad's own calibration
//  once read, until then around a nominal centre.
static short SwitchAxis(unsigned Value, const RXDK_PAD_STATE *State, unsigned Axis)
{
    int v;
    if(State && (State->Calibrated & (Axis < 2 ? 1 : 2)) &&
       State->StickBelow[Axis] && State->StickAbove[Axis])
    {
        v = (int)Value - (int)State->StickCentre[Axis];
        v = (v >= 0) ? v * 32767 / State->StickAbove[Axis] : v * 32768 / State->StickBelow[Axis];
    }
    else
    {
        v = ((int)Value - 2048) * 20;
    }
    if(v > 32767) v = 32767;
    if(v < -32768) v = -32768;
    return (short)v;
}

//  Nine calibration bytes hold six 12-bit values.
static void SwitchUnpack12(const unsigned char *p, unsigned short *v)
{
    unsigned i;
    for(i = 0; i < 3; i++, p += 3)
    {
        v[2 * i] = (unsigned short)(p[0] | ((p[1] & 0x0F) << 8));
        v[2 * i + 1] = (unsigned short)((p[1] >> 4) | (p[2] << 4));
    }
}

//  Reply 0x21 to an SPI read (subcommand 0x10): [13] 0x90, [14] 0x10,
//  [15..18] address, [19] length, [20..] the bytes.
static void SwitchTakeReply(const unsigned char *Report, unsigned Length, RXDK_PAD_STATE *State)
{
    unsigned address;
    unsigned short v[6];
    if(Length < 38 || Report[0] != SWITCH_REPLY_REPORT_ID || Report[14] != SWITCH_SPI_READ || Report[19] < 18)
    {
        return;
    }
    address = Report[15] | (Report[16] << 8);
    if(SWITCH_CAL_LEFT != address)
    {
        return;
    }
    //  Left stick: above X Y, centre X Y, below X Y.
    SwitchUnpack12(Report + 20, v);
    State->StickAbove[0] = v[0]; State->StickAbove[1] = v[1];
    State->StickCentre[0] = v[2]; State->StickCentre[1] = v[3];
    State->StickBelow[0] = v[4]; State->StickBelow[1] = v[5];
    //  Right stick: centre X Y, below X Y, above X Y.
    SwitchUnpack12(Report + 29, v);
    State->StickCentre[2] = v[0]; State->StickCentre[3] = v[1];
    State->StickBelow[2] = v[2]; State->StickBelow[3] = v[3];
    State->StickAbove[2] = v[4]; State->StickAbove[3] = v[5];
    //  An erased calibration reads all ones: keep the nominal one then.
    State->Calibrated = 0;
    if(State->StickCentre[0] != 0xFFF && State->StickAbove[0] && State->StickBelow[0]) State->Calibrated |= 1;
    if(State->StickCentre[2] != 0xFFF && State->StickAbove[2] && State->StickBelow[2]) State->Calibrated |= 2;
}

static int SwitchTranslateInput(const unsigned char *Report, unsigned Length, const RXDK_PAD_STATE *State,
                                RXDK_PAD_GAMEPAD *Gamepad)
{
    unsigned short buttons = 0;
    unsigned char right, shared, left;

    if(Length < SWITCH_INPUT_MIN_LENGTH || Report[0] != SWITCH_INPUT_REPORT_ID)
    {
        return 0;
    }
    right = Report[3];
    shared = Report[4];
    left = Report[5];

    if(left & 0x02) buttons |= PAD_DPAD_UP;
    if(left & 0x01) buttons |= PAD_DPAD_DOWN;
    if(left & 0x08) buttons |= PAD_DPAD_LEFT;
    if(left & 0x04) buttons |= PAD_DPAD_RIGHT;
    if(shared & 0x02) buttons |= PAD_START;
    if(shared & 0x01) buttons |= PAD_BACK;
    if(shared & 0x08) buttons |= PAD_LEFT_THUMB;
    if(shared & 0x04) buttons |= PAD_RIGHT_THUMB;
    Gamepad->wButtons = buttons;

    Gamepad->bAnalogButtons[PAD_A] = (right & 0x04) ? 0xFF : 0;    // B, bottom
    Gamepad->bAnalogButtons[PAD_B] = (right & 0x08) ? 0xFF : 0;    // A, right
    Gamepad->bAnalogButtons[PAD_X] = (right & 0x01) ? 0xFF : 0;    // Y, left
    Gamepad->bAnalogButtons[PAD_Y] = (right & 0x02) ? 0xFF : 0;    // X, top
    Gamepad->bAnalogButtons[PAD_WHITE] = (left & 0x40) ? 0xFF : 0;     // L
    Gamepad->bAnalogButtons[PAD_BLACK] = (right & 0x40) ? 0xFF : 0;    // R
    Gamepad->bAnalogButtons[PAD_LEFT_TRIGGER] = (left & 0x80) ? 0xFF : 0;      // ZL
    Gamepad->bAnalogButtons[PAD_RIGHT_TRIGGER] = (right & 0x80) ? 0xFF : 0;    // ZR

    Gamepad->sThumbLX = SwitchAxis(Report[6] | ((Report[7] & 0x0F) << 8), State, 0);
    Gamepad->sThumbLY = SwitchAxis((Report[7] >> 4) | (Report[8] << 4), State, 1);
    Gamepad->sThumbRX = SwitchAxis(Report[9] | ((Report[10] & 0x0F) << 8), State, 2);
    Gamepad->sThumbRY = SwitchAxis((Report[10] >> 4) | (Report[11] << 4), State, 3);
    return 1;
}

static void SwitchRumbleGrip(unsigned short Motor, unsigned char *Out)
{
    unsigned a = ((unsigned)Motor * 100 / 65535) & ~1u;
    Out[0] = 0x00;
    Out[1] = (unsigned char)(0x01 + 2 * a);
    Out[2] = 0x40;
    Out[3] = (unsigned char)(0x40 + a / 2);
}

static unsigned SwitchPacket(unsigned char ReportId, unsigned char *Sequence,
                             unsigned short LeftMotor, unsigned short RightMotor,
                             unsigned char *Buffer, unsigned BufferSize)
{
    unsigned i;
    if(BufferSize < SWITCH_OUTPUT_LENGTH)
    {
        return 0;
    }
    for(i = 0; i < SWITCH_OUTPUT_LENGTH; i++)
    {
        Buffer[i] = 0;
    }
    Buffer[0] = ReportId;
    Buffer[1] = (unsigned char)(*Sequence & 0x0F);
    *Sequence = (unsigned char)((*Sequence + 1) & 0x0F);
    SwitchRumbleGrip(LeftMotor, Buffer + 2);
    SwitchRumbleGrip(RightMotor, Buffer + 6);
    return SWITCH_OUTPUT_LENGTH;
}

static unsigned SwitchBuildInit(unsigned Index, unsigned Port, unsigned char *Sequence,
                                unsigned char *Buffer, unsigned BufferSize)
{
    static const unsigned char usbCommands[] = {0x02, 0x03, 0x02, 0x04};
    unsigned length;
    if(Index < sizeof(usbCommands))
    {
        if(BufferSize < 2)
        {
            return 0;
        }
        Buffer[0] = SWITCH_USB_REPORT_ID;
        Buffer[1] = usbCommands[Index];
        return 2;
    }
    Index -= sizeof(usbCommands);
    if(Index > 3)
    {
        return 0;
    }
    length = SwitchPacket(SWITCH_SUBCOMMAND_REPORT_ID, Sequence, 0, 0, Buffer, BufferSize);
    if(length)
    {
        switch(Index)
        {
            case 0: Buffer[10] = 0x03; Buffer[11] = 0x30; break;                 // full input reports
            case 1: Buffer[10] = 0x30; Buffer[11] = (unsigned char)(1 << (Port & 3)); break;    // player light
            case 2: Buffer[10] = 0x48; Buffer[11] = 0x01; break;                 // rumble on
            case 3:                                                              // stick calibration
                Buffer[10] = SWITCH_SPI_READ;
                Buffer[11] = (unsigned char)(SWITCH_CAL_LEFT & 0xFF);
                Buffer[12] = (unsigned char)(SWITCH_CAL_LEFT >> 8);
                Buffer[13] = 0;
                Buffer[14] = 0;
                Buffer[15] = 18;
                break;
        }
    }
    return length;
}

//----------------------------------------------------------------------------
//  Xbox One pads, GIP over USB. Every packet starts with a 4-byte header:
//  command, flags, sequence number, payload length.
//  Input 0x20, payload from byte 4: [4] Menu 0x04 View 0x08 A 0x10 B 0x20
//    X 0x40 Y 0x80, [5] up 0x01 down 0x02 left 0x04 right 0x08 LB 0x10
//    RB 0x20 LS 0x40 RS 0x80, [6..9] LT RT (10 bits), [10..17] LX LY RX RY
//    (signed 16 bits, up is positive as on the Xbox).
//  The pad reports nothing until it gets the power-on command 0x05.
//  Rumble 0x09: [5] which motors, [6..7] trigger motors, [8] left, [9] right
//    (0-100), [10] on time, [11] off time, [12] repeat count.
//----------------------------------------------------------------------------
#define GIP_CMD_ACK             0x01
#define GIP_CMD_ANNOUNCE        0x02
#define GIP_FLAG_ACK            0x10
#define GIP_CMD_INPUT           0x20
#define GIP_CMD_POWER           0x05
#define GIP_CMD_IDENTIFY        0x04
#define GIP_CMD_AUTH            0x06
#define GIP_FLAG_CHUNK_START    0x40
#define GIP_FLAG_CHUNK          0x80
#define GIP_CMD_RUMBLE          0x09
#define GIP_FLAG_INTERNAL       0x20
#define GIP_INPUT_MIN_LENGTH    18
#define GIP_RUMBLE_LENGTH       13

static int GipTranslateInput(const unsigned char *Report, unsigned Length, RXDK_PAD_GAMEPAD *Gamepad)
{
    unsigned short buttons = 0;
    unsigned char b0, b1;

    if(Length < GIP_INPUT_MIN_LENGTH || Report[0] != GIP_CMD_INPUT)
    {
        return 0;
    }
    b0 = Report[4];
    b1 = Report[5];
    if(b1 & 0x01) buttons |= PAD_DPAD_UP;
    if(b1 & 0x02) buttons |= PAD_DPAD_DOWN;
    if(b1 & 0x04) buttons |= PAD_DPAD_LEFT;
    if(b1 & 0x08) buttons |= PAD_DPAD_RIGHT;
    if(b0 & 0x04) buttons |= PAD_START;
    if(b0 & 0x08) buttons |= PAD_BACK;
    if(b1 & 0x40) buttons |= PAD_LEFT_THUMB;
    if(b1 & 0x80) buttons |= PAD_RIGHT_THUMB;
    Gamepad->wButtons = buttons;

    Gamepad->bAnalogButtons[PAD_A] = (b0 & 0x10) ? 0xFF : 0;
    Gamepad->bAnalogButtons[PAD_B] = (b0 & 0x20) ? 0xFF : 0;
    Gamepad->bAnalogButtons[PAD_X] = (b0 & 0x40) ? 0xFF : 0;
    Gamepad->bAnalogButtons[PAD_Y] = (b0 & 0x80) ? 0xFF : 0;
    Gamepad->bAnalogButtons[PAD_BLACK] = (b1 & 0x20) ? 0xFF : 0;
    Gamepad->bAnalogButtons[PAD_WHITE] = (b1 & 0x10) ? 0xFF : 0;
    Gamepad->bAnalogButtons[PAD_LEFT_TRIGGER] = (unsigned char)((Report[6] | (Report[7] << 8)) >> 2);
    Gamepad->bAnalogButtons[PAD_RIGHT_TRIGGER] = (unsigned char)((Report[8] | (Report[9] << 8)) >> 2);

    Gamepad->sThumbLX = (short)(Report[10] | (Report[11] << 8));
    Gamepad->sThumbLY = (short)(Report[12] | (Report[13] << 8));
    Gamepad->sThumbRX = (short)(Report[14] | (Report[15] << 8));
    Gamepad->sThumbRY = (short)(Report[16] | (Report[17] << 8));
    return 1;
}

//  Wired Xbox 360 pad (vendor interface FF/5D/01, interrupt IN and OUT). Input:
//  00 14, buttons (16 bits: up down left right start back LS RS, LB RB guide -
//  A B X Y), LT, RT, then LX LY RX RY (16 bits, y up), as the Xbox pad's. Other
//  messages (01 LED, 03 rumble state, 08 link) have other first bytes. Output:
//  00 08 00 <left> <right> 00 00 00 for the motors, 01 03 <06 + player> for the
//  ring light (it blinks until told). No start-up is needed.
#define X360_INPUT_LENGTH       14
#define X360_RUMBLE_LENGTH      8
#define X360_LED_LENGTH         3
#define X360_LED_PLAYER1        0x06

static int X360TranslateInput(const unsigned char *Report, unsigned Length, RXDK_PAD_GAMEPAD *Gamepad)
{
    unsigned short buttons = 0;
    unsigned char b0, b1;

    if(Length < X360_INPUT_LENGTH || Report[0] != 0x00 || Report[1] < X360_INPUT_LENGTH)
    {
        return 0;
    }
    b0 = Report[2];
    b1 = Report[3];
    if(b0 & 0x01) buttons |= PAD_DPAD_UP;
    if(b0 & 0x02) buttons |= PAD_DPAD_DOWN;
    if(b0 & 0x04) buttons |= PAD_DPAD_LEFT;
    if(b0 & 0x08) buttons |= PAD_DPAD_RIGHT;
    if(b0 & 0x10) buttons |= PAD_START;
    if(b0 & 0x20) buttons |= PAD_BACK;
    if(b0 & 0x40) buttons |= PAD_LEFT_THUMB;
    if(b0 & 0x80) buttons |= PAD_RIGHT_THUMB;
    Gamepad->wButtons = buttons;

    Gamepad->bAnalogButtons[PAD_A] = (b1 & 0x10) ? 0xFF : 0;
    Gamepad->bAnalogButtons[PAD_B] = (b1 & 0x20) ? 0xFF : 0;
    Gamepad->bAnalogButtons[PAD_X] = (b1 & 0x40) ? 0xFF : 0;
    Gamepad->bAnalogButtons[PAD_Y] = (b1 & 0x80) ? 0xFF : 0;
    Gamepad->bAnalogButtons[PAD_BLACK] = (b1 & 0x02) ? 0xFF : 0;   // RB
    Gamepad->bAnalogButtons[PAD_WHITE] = (b1 & 0x01) ? 0xFF : 0;   // LB
    Gamepad->bAnalogButtons[PAD_LEFT_TRIGGER] = Report[4];
    Gamepad->bAnalogButtons[PAD_RIGHT_TRIGGER] = Report[5];

    Gamepad->sThumbLX = (short)(Report[6] | (Report[7] << 8));
    Gamepad->sThumbLY = (short)(Report[8] | (Report[9] << 8));
    Gamepad->sThumbRX = (short)(Report[10] | (Report[11] << 8));
    Gamepad->sThumbRY = (short)(Report[12] | (Report[13] << 8));
    return 1;
}

static unsigned X360BuildRumble(unsigned short LeftMotor, unsigned short RightMotor,
                                unsigned char *Buffer, unsigned BufferSize)
{
    if(BufferSize < X360_RUMBLE_LENGTH)
    {
        return 0;
    }
    Buffer[0] = 0x00;
    Buffer[1] = X360_RUMBLE_LENGTH;
    Buffer[2] = 0x00;
    Buffer[3] = (unsigned char)(LeftMotor >> 8);    // the big motor
    Buffer[4] = (unsigned char)(RightMotor >> 8);   // the small one
    Buffer[5] = 0x00;
    Buffer[6] = 0x00;
    Buffer[7] = 0x00;
    return X360_RUMBLE_LENGTH;
}

static unsigned X360BuildLed(unsigned Port, unsigned char *Buffer, unsigned BufferSize)
{
    if(BufferSize < X360_LED_LENGTH)
    {
        return 0;
    }
    Buffer[0] = 0x01;
    Buffer[1] = X360_LED_LENGTH;
    Buffer[2] = (unsigned char)(X360_LED_PLAYER1 + (Port & 3));
    return X360_LED_LENGTH;
}

//  A GIP length or chunk offset: 7 bits a byte, low first, 0x80 = more.
static unsigned GipVarint(const unsigned char *Report, unsigned Length, unsigned *At)
{
    unsigned value = 0, shift = 0;
    while(*At < Length && shift < 28)
    {
        unsigned char b = Report[(*At)++];
        value |= (unsigned)(b & 0x7F) << shift;
        shift += 7;
        if(!(b & 0x80)) break;
    }
    return value;
}

static unsigned GipPacket(unsigned char *Buffer, unsigned BufferSize, unsigned char *Sequence,
                          unsigned char Command, unsigned char Flags,
                          const unsigned char *Payload, unsigned PayloadLength)
{
    unsigned i;
    if(BufferSize < 4 + PayloadLength)
    {
        return 0;
    }
    if(0 == *Sequence) *Sequence = 1;   // sequence numbers run 1-255
    Buffer[0] = Command;
    Buffer[1] = Flags;
    Buffer[2] = (*Sequence)++;
    Buffer[3] = (unsigned char)PayloadLength;
    for(i = 0; i < PayloadLength; i++)
    {
        Buffer[4 + i] = Payload[i];
    }
    return 4 + PayloadLength;
}

//  Motor speed, 0-65535, to the pad's 0-100.
static unsigned char GipMotor(unsigned short Speed)
{
    return (unsigned char)(((unsigned)Speed * 100 + 32767) / 65535);
}

static unsigned GipBuildRumble(unsigned char *Sequence, unsigned short LeftMotor, unsigned short RightMotor,
                               unsigned char *Buffer, unsigned BufferSize)
{
    unsigned char payload[GIP_RUMBLE_LENGTH - 4] = {
        0x00, 0x0F,             // all motors
        0x00, 0x00,             // trigger motors off
        0x00, 0x00,             // left, right (below)
        0xFF, 0x00, 0xFF        // on until changed
    };
    payload[4] = GipMotor(LeftMotor);
    payload[5] = GipMotor(RightMotor);
    return GipPacket(Buffer, BufferSize, Sequence, GIP_CMD_RUMBLE, 0x00, payload, sizeof(payload));
}

//  Start-up steps. At open: power on, then (S and later) the second power
//  packet, then motors off; a Microsoft pad needs no more, and answers nothing
//  before it is powered on. A pad that announces itself (GIP_CMD_ANNOUNCE)
//  gets Windows' round instead, from GIP_ANNOUNCED_FIRST: ask for its
//  identity and wait for all of it, power on, then say authentication is
//  done. Some pads made by others need that: one (Winbrook) announces over and
//  over until asked who it is, and like PDP pads sends no input until told
//  authentication is done.
enum { GIP_STEP_IDENTIFY, GIP_STEP_POWER, GIP_STEP_AUTH_DONE, GIP_STEP_POWER_S, GIP_STEP_MOTORS, GIP_STEP_END };
#define GIP_ANNOUNCED_FIRST 8

static unsigned GipStep(unsigned Kind, unsigned Index)
{
    static const unsigned char atOpen[] = {GIP_STEP_POWER, GIP_STEP_POWER_S, GIP_STEP_MOTORS, GIP_STEP_END};
    static const unsigned char announced[] = {GIP_STEP_IDENTIFY, GIP_STEP_POWER, GIP_STEP_AUTH_DONE,
                                              GIP_STEP_POWER_S, GIP_STEP_MOTORS, GIP_STEP_END};
    const unsigned char *step = atOpen;
    if(Index >= GIP_ANNOUNCED_FIRST)
    {
        step = announced;
        Index -= GIP_ANNOUNCED_FIRST;
    }
    for(;; step++)
    {
        if(GIP_STEP_END == *step) return GIP_STEP_END;
        if(GIP_STEP_POWER_S == *step && RXDK_PAD_XBOXONE == Kind) continue;   // the first One has no S packet
        if(0 == Index--) return *step;
    }
}

static unsigned GipBuildInit(unsigned Kind, unsigned Index, unsigned char *Sequence,
                             unsigned char *Buffer, unsigned BufferSize)
{
    static const unsigned char powerOn[] = {0x00};
    static const unsigned char authDone[] = {0x01, 0x00};
    unsigned length;
    switch(GipStep(Kind, Index))
    {
        case GIP_STEP_IDENTIFY:
            return GipPacket(Buffer, BufferSize, Sequence, GIP_CMD_IDENTIFY, GIP_FLAG_INTERNAL, powerOn, 0);
        case GIP_STEP_POWER:
            return GipPacket(Buffer, BufferSize, Sequence, GIP_CMD_POWER, GIP_FLAG_INTERNAL, powerOn, 1);
        case GIP_STEP_AUTH_DONE:    // 06 20 seq 02 01 00
            return GipPacket(Buffer, BufferSize, Sequence, GIP_CMD_AUTH, GIP_FLAG_INTERNAL, authDone, 2);
        case GIP_STEP_POWER_S:
            //  One S and later: 05 20 seq 0F 06. The fourth byte is not this
            //  packet's payload length; the pads expect it as it is.
            length = GipPacket(Buffer, BufferSize, Sequence, GIP_CMD_POWER, GIP_FLAG_INTERNAL, powerOn, 1);
            if(length)
            {
                Buffer[3] = 0x0F;
                Buffer[4] = 0x06;
            }
            return length;
        case GIP_STEP_MOTORS:
            return GipBuildRumble(Sequence, 0, 0, Buffer, BufferSize);
        default:
            return 0;
    }
}

//----------------------------------------------------------------------------
//  Dispatch
//----------------------------------------------------------------------------
//----------------------------------------------------------------------------
//  Valve Steam Controller, by cable (28de:1102) or through its wireless dongle
//  (28de:1142, one pad interface per paired controller). Its pad interface is
//  a vendor HID report of 64 bytes each way; commands go as feature reports:
//  [0] command, [1] payload length, then the payload.
//  Until told otherwise it works as a keyboard and mouse ("lizard mode"):
//  clearing its mappings (81) and setting both trackpads to no mouse or keys
//  (87, registers 07 and 08 = 07) stops that.
//  Input: [0] 01, [2] message type (01 input, 03 wireless connect or
//  disconnect, 04 battery), [3] length, then for input:
//    [8]  RT click 0x01, LT click 0x02, RB 0x04, LB 0x08, Y 0x10, B 0x20,
//         X 0x40, A 0x80
//    [9]  left trackpad clicked up 0x01, right 0x02, left 0x04, down 0x08,
//         Back 0x10, Steam 0x20, Start 0x40, left grip 0x80
//    [10] right grip 0x01, left trackpad click 0x02, right trackpad click 0x04,
//         left trackpad touched 0x08, right trackpad touched 0x10,
//         stick click 0x40, stick and left trackpad both in use 0x80
//    [11] [12] LT, RT (0-255)
//    [16..19] stick X, Y, or the left trackpad's touch when [10] & 0x08
//             (signed 16 bits, up is positive); with both in use the reports
//             alternate between the two
//    [20..23] right trackpad X, Y
//  Wireless connect message: [4] 01 disconnected, 02 connected.
//  It has no rumble motors: its trackpads have haptic actuators, pulsed with
//  command 8F, 8 bytes: [2] which (0 right, 1 left), [3..4] on time (us),
//  [5..6] off time (us), [7..8] repeat count, [9] gain (FF felt best). No command stops a running pulse. It ignores the
//  7-byte form, and 2 (both) does nothing: one command per trackpad. The left
//  motor drives the left trackpad, the right motor the right one.
//----------------------------------------------------------------------------
#define STEAM_REPORT_LENGTH         64
#define STEAM_MSG_INPUT             0x01
#define STEAM_MSG_CONNECT           0x03
#define STEAM_CONNECTED             0x02
#define STEAM_CMD_CLEAR_MAPPINGS    0x81
#define STEAM_CMD_WRITE_REGISTER    0x87
#define STEAM_CMD_HAPTIC_PULSE      0x8F
#define STEAM_REG_LPAD_MODE         0x07
#define STEAM_REG_RPAD_MODE         0x08
#define STEAM_REG_RPAD_MARGIN       0x18
#define STEAM_TRACKPAD_NONE         0x07
#define STEAM_HAPTIC_RIGHT          0
#define STEAM_HAPTIC_LEFT           1
#define STEAM_HAPTIC_PERIOD_US      40000   // a 25 Hz thump: felt as rumble, little sound (tried on the pad)
#define STEAM_HAPTIC_GAIN           0xFF
#define STEAM_HAPTIC_REPEAT         13      // 520 ms: no command stops a running pulse, so
                                            // it is kept short and sent again (RxdkPadOutputRefreshMs)
#define STEAM_HAPTIC_REFRESH_MS     500

static int IsSteam(unsigned Kind)
{
    return RXDK_PAD_STEAM == Kind || RXDK_PAD_STEAM_DONGLE == Kind;
}

static unsigned SteamCommand(unsigned char Command, const unsigned char *Payload, unsigned Length,
                             unsigned char *Buffer, unsigned BufferSize)
{
    unsigned i;
    if(BufferSize < STEAM_REPORT_LENGTH || Length > STEAM_REPORT_LENGTH - 2)
    {
        return 0;
    }
    for(i = 0; i < STEAM_REPORT_LENGTH; i++)
    {
        Buffer[i] = 0;
    }
    Buffer[0] = Command;
    Buffer[1] = (unsigned char)Length;
    for(i = 0; i < Length; i++)
    {
        Buffer[2 + i] = Payload[i];
    }
    return STEAM_REPORT_LENGTH;
}

static unsigned SteamBuildInit(unsigned Index, unsigned char *Buffer, unsigned BufferSize)
{
    static const unsigned char noMouse[] = {
        STEAM_REG_LPAD_MODE, STEAM_TRACKPAD_NONE, 0x00,
        STEAM_REG_RPAD_MODE, STEAM_TRACKPAD_NONE, 0x00,
        STEAM_REG_RPAD_MARGIN, 0x00, 0x00,
    };
    switch(Index)
    {
        case 0:  return SteamCommand(STEAM_CMD_CLEAR_MAPPINGS, 0, 0, Buffer, BufferSize);
        case 1:  return SteamCommand(STEAM_CMD_WRITE_REGISTER, noMouse, sizeof(noMouse), Buffer, BufferSize);
        default: return 0;
    }
}

static unsigned SteamBuildPulse(unsigned char Side, unsigned short Level,
                                unsigned char *Buffer, unsigned BufferSize)
{
    unsigned char pulse[8];
    unsigned on, off, repeat;
    //  Off: nothing is sent. No command stops a running pulse (tried on the
    //  pad), so it simply runs out within STEAM_HAPTIC_REPEAT periods. (All
    //  zero timings may also be what switched the controller off.)
    if(0 == Level)
    {
        return 0;
    }
    //  Stronger is a longer on part of each period (4 to 20 ms of 40).
    on = 4000 + (Level * 16000u) / 65535u;
    off = STEAM_HAPTIC_PERIOD_US - on;
    repeat = STEAM_HAPTIC_REPEAT;
    pulse[0] = Side;
    pulse[1] = (unsigned char)on;
    pulse[2] = (unsigned char)(on >> 8);
    pulse[3] = (unsigned char)off;
    pulse[4] = (unsigned char)(off >> 8);
    pulse[5] = (unsigned char)repeat;
    pulse[6] = (unsigned char)(repeat >> 8);
    pulse[7] = STEAM_HAPTIC_GAIN;
    return SteamCommand(STEAM_CMD_HAPTIC_PULSE, pulse, sizeof(pulse), Buffer, BufferSize);
}

static short SteamAxis(const unsigned char *p)
{
    return (short)(p[0] | (p[1] << 8));
}

static int SteamTranslateInput(const unsigned char *Report, unsigned Length, RXDK_PAD_GAMEPAD *Gamepad)
{
    unsigned short buttons = 0;
    unsigned char b8, b9, b10;
    if(Length < 24 || 0x01 != Report[0] || STEAM_MSG_INPUT != Report[2])
    {
        return 0;
    }
    b8 = Report[8];
    b9 = Report[9];
    b10 = Report[10];
    if(b9 & 0x01) buttons |= PAD_DPAD_UP;
    if(b9 & 0x08) buttons |= PAD_DPAD_DOWN;
    if(b9 & 0x04) buttons |= PAD_DPAD_LEFT;
    if(b9 & 0x02) buttons |= PAD_DPAD_RIGHT;
    if(b9 & 0x40) buttons |= PAD_START;
    if(b9 & 0x10) buttons |= PAD_BACK;
    if(b10 & 0x40) buttons |= PAD_LEFT_THUMB;
    if(b10 & 0x04) buttons |= PAD_RIGHT_THUMB;
    Gamepad->wButtons = buttons;

    Gamepad->bAnalogButtons[PAD_A] = (b8 & 0x80) ? 0xFF : 0;
    Gamepad->bAnalogButtons[PAD_B] = (b8 & 0x20) ? 0xFF : 0;
    Gamepad->bAnalogButtons[PAD_X] = (b8 & 0x40) ? 0xFF : 0;
    Gamepad->bAnalogButtons[PAD_Y] = (b8 & 0x10) ? 0xFF : 0;
    Gamepad->bAnalogButtons[PAD_BLACK] = (b8 & 0x04) ? 0xFF : 0;
    Gamepad->bAnalogButtons[PAD_WHITE] = (b8 & 0x08) ? 0xFF : 0;
    Gamepad->bAnalogButtons[PAD_LEFT_TRIGGER] = Report[11];
    Gamepad->bAnalogButtons[PAD_RIGHT_TRIGGER] = Report[12];

    //  [16..19] is the stick unless the left trackpad is touched. With both in
    //  use the reports alternate: the stick keeps its last value meanwhile.
    if(!(b10 & 0x08))
    {
        Gamepad->sThumbLX = SteamAxis(Report + 16);
        Gamepad->sThumbLY = SteamAxis(Report + 18);
    } else if(!(b10 & 0x80))
    {
        Gamepad->sThumbLX = 0;
        Gamepad->sThumbLY = 0;
    }
    if(b10 & 0x10)
    {
        Gamepad->sThumbRX = SteamAxis(Report + 20);
        Gamepad->sThumbRY = SteamAxis(Report + 22);
    } else
    {
        Gamepad->sThumbRX = 0;
        Gamepad->sThumbRY = 0;
    }
    return 1;
}

unsigned RxdkPadIdentify(unsigned short VendorId, unsigned short ProductId,
                         unsigned char InterfaceClass, unsigned char InterfaceSubClass,
                         unsigned char InterfaceProtocol)
{
    (void)*(volatile const char *)RxdkPadSupportMarker;
    if(0x03 == InterfaceClass &&
       0x054C == VendorId && (0x05C4 == ProductId || 0x09CC == ProductId))
    {
        return RXDK_PAD_DUALSHOCK4;
    }
    if(0x03 == InterfaceClass &&
       0x054C == VendorId && (0x0CE6 == ProductId || 0x0DF2 == ProductId))
    {
        return RXDK_PAD_DUALSENSE;
    }
    if(0x03 == InterfaceClass &&
       ((0x0F0D == VendorId && (0x0092 == ProductId || 0x00C1 == ProductId)) ||           // HORI Pokken, HORIPAD
        (0x20D6 == VendorId && (0xA711 == ProductId || 0xA712 == ProductId ||             // PowerA
                                0xA713 == ProductId)) ||
        (0x0E6F == VendorId && (0x0180 == ProductId || 0x0181 == ProductId ||             // PDP
                                0x0184 == ProductId || 0x0185 == ProductId ||
                                0x0186 == ProductId || 0x0187 == ProductId || 0x0188 == ProductId))))
    {
        return RXDK_PAD_SWITCH_HID;
    }
    if(0x03 == InterfaceClass && 0x0955 == VendorId && 0x7214 == ProductId)
    {
        return RXDK_PAD_SHIELD;
    }
    if(0x03 == InterfaceClass && 0x057E == VendorId && 0x2009 == ProductId)
    {
        return RXDK_PAD_SWITCH_PRO;
    }
    if(0x03 == InterfaceClass && 0x057E == VendorId && 0x200E == ProductId)
    {
        return RXDK_PAD_JOYCON_GRIP;
    }
    //  Not its keyboard and mouse interfaces (HID boot subclass 1).
    if(0x03 == InterfaceClass && 0x00 == InterfaceSubClass && 0x28DE == VendorId)
    {
        if(0x1102 == ProductId) return RXDK_PAD_STEAM;
        if(0x1142 == ProductId) return RXDK_PAD_STEAM_DONGLE;
    }
    //  Every wired Xbox 360 pad has this one (its others are the headset and
    //  security interfaces, 5D/03, 5D/02 and FD/13), clones included.
    if(0xFF == InterfaceClass && 0x5D == InterfaceSubClass && 0x01 == InterfaceProtocol)
    {
        return RXDK_PAD_XBOX360;
    }
    //  Every GIP pad has this vendor-specific interface, whoever makes it.
    if(0xFF == InterfaceClass && 0x47 == InterfaceSubClass && 0xD0 == InterfaceProtocol)
    {
        if(0x045E == VendorId && (0x02EA == ProductId || 0x0B00 == ProductId || 0x0B12 == ProductId))
        {
            return RXDK_PAD_XBOXONE_S;
        }
        return RXDK_PAD_XBOXONE;
    }
    return RXDK_PAD_NONE;
}

int RxdkPadTakesInterface(unsigned Kind, unsigned char InterfaceNumber)
{
    return RXDK_PAD_STEAM_DONGLE != Kind || 1 == InterfaceNumber;
}

const char *RxdkPadName(unsigned Kind)
{
    switch(Kind)
    {
        case RXDK_PAD_DUALSHOCK4: return "DualShock 4";
        case RXDK_PAD_XBOXONE:    return "Xbox One pad";
        case RXDK_PAD_XBOXONE_S:  return "Xbox One S/Series pad";
        case RXDK_PAD_SHIELD:     return "NVIDIA Shield controller";
        case RXDK_PAD_SWITCH_PRO: return "Switch Pro Controller";
        case RXDK_PAD_JOYCON_GRIP: return "Joy-Con charging grip";
        case RXDK_PAD_DUALSENSE:  return "DualSense";
        case RXDK_PAD_CAPTURE:    return "unknown pad, capturing its reports";
        case RXDK_PAD_SWITCH_HID: return "wired Switch pad";
        case RXDK_PAD_STEAM:      return "Steam Controller";
        case RXDK_PAD_STEAM_DONGLE: return "Steam Controller (wireless)";
        case RXDK_PAD_XBOX360:    return "Xbox 360 pad";
        default:                  return "unknown pad";
    }
}

int RxdkPadIsHid(unsigned Kind)
{
    return RXDK_PAD_DUALSHOCK4 == Kind || RXDK_PAD_SHIELD == Kind || IsSwitch(Kind) ||
           RXDK_PAD_DUALSENSE == Kind || RXDK_PAD_SWITCH_HID == Kind || IsSteam(Kind);
}

int RxdkPadOutputIsFeature(unsigned Kind)
{
    return IsSteam(Kind);
}

int RxdkPadUsesInterruptOut(unsigned Kind)
{
    //  A DualShock 4 (and pads using its IDs) or DualSense takes its output report on
    //  interrupt-OUT, as Linux sends it; some ignore it as SET_REPORT. A pad
    //  without that endpoint still gets SET_REPORT (XID_fBuildForeignOutput).
    return RXDK_PAD_XBOXONE == Kind || RXDK_PAD_XBOXONE_S == Kind || IsSwitch(Kind) ||
           RXDK_PAD_DUALSHOCK4 == Kind || RXDK_PAD_DUALSENSE == Kind || RXDK_PAD_XBOX360 == Kind;
}

#define SWITCH_SETTLE_MS        300 // before its first start-up packet
#define SWITCH_ANSWER_MS        500 // longest wait for an answer
#define SWITCH_NO_ANSWER_MS     100 // after 80 04, which has none

unsigned RxdkPadInitSettle(unsigned Kind)
{
    return IsSwitch(Kind) ? SWITCH_SETTLE_MS : 0;
}

// Switch Pro Controller answers: a USB command 80 nn gets 81 nn (80 04 gets
// none); a subcommand (report 01, its ID at [10]) gets report 21 with the ID at [14].
// A GIP pad (Xbox One) answers the identity request with its identity, in
// chunks; power it on once the last has come (Windows waits for it too, and
// some pads ignore a power-on that comes during it).
#define GIP_IDENTIFY_MS 1000

unsigned RxdkPadInitWait(unsigned Kind, const unsigned char *Packet, unsigned Length, RXDK_PAD_AWAIT *Await)
{
    Await->Id = 0;
    Await->Value = 0;
    if((RXDK_PAD_XBOXONE == Kind || RXDK_PAD_XBOXONE_S == Kind) && Length >= 4 && GIP_CMD_IDENTIFY == Packet[0])
    {
        Await->Id = GIP_CMD_IDENTIFY;
        return GIP_IDENTIFY_MS;
    }
    if(!IsSwitch(Kind) || Length < 2)
    {
        return 0;
    }
    if(SWITCH_USB_REPORT_ID == Packet[0])
    {
        if(0x04 == Packet[1])
        {
            return SWITCH_NO_ANSWER_MS;
        }
        Await->Id = 0x81;
        Await->Value = Packet[1];
        return SWITCH_ANSWER_MS;
    }
    if(SWITCH_SUBCOMMAND_REPORT_ID == Packet[0] && Length > 10)
    {
        Await->Id = 0x21;
        Await->Value = Packet[10];
        return SWITCH_ANSWER_MS;
    }
    return SWITCH_NO_ANSWER_MS;
}

int RxdkPadInitReplied(unsigned Kind, const RXDK_PAD_AWAIT *Await, const unsigned char *Report, unsigned Length)
{
    if((RXDK_PAD_XBOXONE == Kind || RXDK_PAD_XBOXONE_S == Kind) && GIP_CMD_IDENTIFY == Await->Id)
    {
        //  The identity whole: not chunked, or its closing chunk (no data).
        unsigned at = 3;
        if(Length < 4 || GIP_CMD_IDENTIFY != Report[0])
        {
            return 0;
        }
        return !(Report[1] & GIP_FLAG_CHUNK) || 0 == GipVarint(Report, Length, &at);
    }
    if(!IsSwitch(Kind) || 0 == Await->Id || Length < 2 || Report[0] != Await->Id)
    {
        return 0;
    }
    if(0x81 == Await->Id)
    {
        return Report[1] == Await->Value;
    }
    return Length > 14 && Report[14] == Await->Value;
}

int RxdkPadTalksWhenIdle(unsigned Kind)
{
    return RXDK_PAD_XBOXONE == Kind || RXDK_PAD_XBOXONE_S == Kind;
}

int RxdkPadTranslateInput(unsigned Kind, const unsigned char *Report, unsigned Length,
                          const RXDK_PAD_STATE *State, RXDK_PAD_GAMEPAD *Gamepad)
{
    switch(Kind)
    {
        case RXDK_PAD_DUALSHOCK4: return Ds4TranslateInput(Report, Length, Gamepad);
        case RXDK_PAD_XBOXONE:
        case RXDK_PAD_XBOXONE_S:  return GipTranslateInput(Report, Length, Gamepad);
        case RXDK_PAD_SHIELD:     return ShieldTranslateInput(Report, Length, Gamepad);
        case RXDK_PAD_SWITCH_PRO: return SwitchTranslateInput(Report, Length, State, Gamepad);
        case RXDK_PAD_JOYCON_GRIP:
            return Length >= RXDK_PAD_MERGE_REPORT && RxdkPadMergeInput(Kind, Report, State, 0, 0, Gamepad);
        case RXDK_PAD_DUALSENSE:  return Ds5TranslateInput(Report, Length, Gamepad);
        case RXDK_PAD_SWITCH_HID: return SwitchHidTranslateInput(Report, Length, Gamepad);
        case RXDK_PAD_STEAM:
        case RXDK_PAD_STEAM_DONGLE: return SteamTranslateInput(Report, Length, Gamepad);
        case RXDK_PAD_XBOX360:    return X360TranslateInput(Report, Length, Gamepad);
        default:                  return 0;
    }
}

void RxdkPadTakeReply(unsigned Kind, const unsigned char *Report, unsigned Length, RXDK_PAD_STATE *State)
{
    if(IsSwitch(Kind) && State)
    {
        SwitchTakeReply(Report, Length, State);
    }
}

unsigned RxdkPadRestartIndex(unsigned Kind)
{
    return RXDK_PAD_XBOXONE == Kind || RXDK_PAD_XBOXONE_S == Kind ? GIP_ANNOUNCED_FIRST : 0;
}

int RxdkPadIsRestart(unsigned Kind, const unsigned char *Report, unsigned Length)
{
    //  A GIP pad announces itself (0x02, with its identity) when it starts. A
    //  Steam Controller that pairs with its dongle (switched on, or back in
    //  range) needs its settings again: the dongle says it connected.
    if(RXDK_PAD_STEAM_DONGLE == Kind)
    {
        return Length >= 5 && 0x01 == Report[0] && STEAM_MSG_CONNECT == Report[2] && STEAM_CONNECTED == Report[4];
    }
    return (RXDK_PAD_XBOXONE == Kind || RXDK_PAD_XBOXONE_S == Kind) &&
           Length >= 4 && GIP_CMD_ANNOUNCE == Report[0];
}

unsigned RxdkPadBuildAck(unsigned Kind, const unsigned char *Report, unsigned Length, RXDK_PAD_STATE *State,
                         unsigned char *Buffer, unsigned BufferSize, unsigned char *ReportId)
{
    unsigned at = 3, size, offset = 0, received, remaining = 0;
    unsigned char flags;
    *ReportId = 0;
    if((RXDK_PAD_XBOXONE != Kind && RXDK_PAD_XBOXONE_S != Kind) || Length < 4 || BufferSize < 13)
    {
        return 0;
    }
    flags = Report[1];
    //  A chunked message (the identity): after the length comes the offset of
    //  this chunk, or in the first chunk the length of the whole message.
    size = GipVarint(Report, Length, &at);
    if(flags & GIP_FLAG_CHUNK)
    {
        offset = GipVarint(Report, Length, &at);
        if(flags & GIP_FLAG_CHUNK_START)
        {
            if(State) State->GipChunkTotal = (unsigned short)offset;
            offset = 0;
        }
    }
    if(!(flags & GIP_FLAG_ACK))
    {
        return 0;
    }
    received = offset + size;
    if((flags & GIP_FLAG_CHUNK) && State && State->GipChunkTotal > received)
    {
        remaining = State->GipChunkTotal - received;
    }
    //  01 20 <its sequence> 09, then: 00, the command acknowledged, 20 (system
    //  message), the bytes received so far (16 bits), 00 00, the bytes still
    //  to come (16 bits).
    Buffer[0] = GIP_CMD_ACK;
    Buffer[1] = (unsigned char)(GIP_FLAG_INTERNAL | (flags & 0x0F));
    Buffer[2] = Report[2];
    Buffer[3] = 9;
    Buffer[4] = 0x00;
    Buffer[5] = Report[0];
    Buffer[6] = (unsigned char)(GIP_FLAG_INTERNAL | (flags & 0x0F));
    Buffer[7] = (unsigned char)received;
    Buffer[8] = (unsigned char)(received >> 8);
    Buffer[9] = 0x00;
    Buffer[10] = 0x00;
    Buffer[11] = (unsigned char)remaining;
    Buffer[12] = (unsigned char)(remaining >> 8);
    return 13;
}

unsigned RxdkPadBuildReset(unsigned Kind, unsigned char *Sequence,
                           unsigned char *Buffer, unsigned BufferSize, unsigned char *ReportId)
{
    static const unsigned char powerReset[] = {0x07};
    *ReportId = 0;
    if(RXDK_PAD_XBOXONE == Kind || RXDK_PAD_XBOXONE_S == Kind)
    {
        return GipPacket(Buffer, BufferSize, Sequence, GIP_CMD_POWER, GIP_FLAG_INTERNAL, powerReset, 1);
    }
    return 0;
}

unsigned RxdkPadBuildInit(unsigned Kind, unsigned Index, unsigned Port, unsigned char *Sequence,
                          unsigned char *Buffer, unsigned BufferSize, unsigned char *ReportId)
{
    *ReportId = 0;
    switch(Kind)
    {
        case RXDK_PAD_DUALSHOCK4: // motors off and the port colour
            return 0 == Index ? Ds4BuildOutput(Port, 0, 0, Buffer, BufferSize, ReportId) : 0;
        case RXDK_PAD_DUALSENSE: // end the start-up glow, then motors off and the port colour
            return Index < 2 ? Ds5BuildOutput(Port, 0, 0, 0 == Index, Buffer, BufferSize, ReportId) : 0;
        case RXDK_PAD_XBOXONE:
        case RXDK_PAD_XBOXONE_S:
            return GipBuildInit(Kind, Index, Sequence, Buffer, BufferSize);
        case RXDK_PAD_SWITCH_PRO:
        case RXDK_PAD_JOYCON_GRIP:
            return SwitchBuildInit(Index, Port, Sequence, Buffer, BufferSize);
        case RXDK_PAD_SHIELD:   // host command 0x35: the host is on USB
            if(0 == Index && ShieldBuildOutput(0, 0, Buffer, BufferSize, ReportId))
            {
                Buffer[1] = SHIELD_HOSTCMD_USB_INIT;
                return SHIELD_HOSTCMD_LENGTH;
            }
            return 0;
        case RXDK_PAD_STEAM:    // keyboard and mouse off
        case RXDK_PAD_STEAM_DONGLE:
            return SteamBuildInit(Index, Buffer, BufferSize);
        case RXDK_PAD_XBOX360:  // the ring light for the port
            return 0 == Index ? X360BuildLed(Port, Buffer, BufferSize) : 0;
        default:
            return 0;
    }
}

unsigned RxdkPadBuildOutput(unsigned Kind, unsigned Port, unsigned char *Sequence,
                            unsigned short LeftMotor, unsigned short RightMotor,
                            unsigned char *Buffer, unsigned BufferSize,
                            unsigned char *ReportId)
{
    *ReportId = 0;
    switch(Kind)
    {
        case RXDK_PAD_DUALSHOCK4:
            return Ds4BuildOutput(Port, LeftMotor, RightMotor, Buffer, BufferSize, ReportId);
        case RXDK_PAD_XBOXONE:
        case RXDK_PAD_XBOXONE_S:
            return GipBuildRumble(Sequence, LeftMotor, RightMotor, Buffer, BufferSize);
        case RXDK_PAD_SHIELD:
            return ShieldBuildOutput(LeftMotor, RightMotor, Buffer, BufferSize, ReportId);
        case RXDK_PAD_SWITCH_PRO:
        case RXDK_PAD_JOYCON_GRIP:
            return SwitchPacket(SWITCH_RUMBLE_REPORT_ID, Sequence, LeftMotor, RightMotor, Buffer, BufferSize);
        case RXDK_PAD_DUALSENSE:
            return Ds5BuildOutput(Port, LeftMotor, RightMotor, 0, Buffer, BufferSize, ReportId);
        case RXDK_PAD_STEAM:
        case RXDK_PAD_STEAM_DONGLE:
            return SteamBuildPulse(STEAM_HAPTIC_LEFT, LeftMotor, Buffer, BufferSize);
        case RXDK_PAD_XBOX360:
            return X360BuildRumble(LeftMotor, RightMotor, Buffer, BufferSize);
        default:
            return 0;
    }
}

int RxdkPadMergeInput(unsigned Kind, const unsigned char *A, const RXDK_PAD_STATE *StateA,
                      const unsigned char *B, const RXDK_PAD_STATE *StateB, RXDK_PAD_GAMEPAD *Gamepad)
{
    unsigned char r[RXDK_PAD_MERGE_REPORT];
    const unsigned char *left, *right;
    const RXDK_PAD_STATE *ls, *rs;
    RXDK_PAD_STATE state;
    unsigned i;

    if(RXDK_PAD_JOYCON_GRIP != Kind)
    {
        return 0;
    }
    if(B && SWITCH_INPUT_REPORT_ID != B[0])
    {
        B = 0;
    }
    if(!A || SWITCH_INPUT_REPORT_ID != A[0])
    {
        A = B;
        StateA = StateB;
        B = 0;
    }
    if(!A)
    {
        return 0;
    }
    for(i = 0; i < RXDK_PAD_MERGE_REPORT; i++)
    {
        r[i] = A[i];
    }
    left = right = A;
    ls = rs = StateA;
    if(B)
    {
        r[3] |= B[3];
        r[4] |= B[4];
        r[5] |= B[5];
        //  Each stick from the Joy-Con that has it: the one with its
        //  calibration, else the one whose report is not zero there.
        if((StateB->Calibrated & 1) && !(StateA->Calibrated & 1) ? 1 :
           (StateA->Calibrated & 1) && !(StateB->Calibrated & 1) ? 0 : !(A[6] | A[7] | A[8]))
        {
            left = B;
            ls = StateB;
        }
        if((StateB->Calibrated & 2) && !(StateA->Calibrated & 2) ? 1 :
           (StateA->Calibrated & 2) && !(StateB->Calibrated & 2) ? 0 : !(A[9] | A[10] | A[11]))
        {
            right = B;
            rs = StateB;
        }
    }
    state = *StateA;
    state.Calibrated = 0;
    for(i = 0; i < 2; i++)
    {
        state.StickCentre[i] = ls->StickCentre[i];
        state.StickBelow[i] = ls->StickBelow[i];
        state.StickAbove[i] = ls->StickAbove[i];
        state.StickCentre[2 + i] = rs->StickCentre[2 + i];
        state.StickBelow[2 + i] = rs->StickBelow[2 + i];
        state.StickAbove[2 + i] = rs->StickAbove[2 + i];
    }
    state.Calibrated = (unsigned char)((ls->Calibrated & 1) | (rs->Calibrated & 2));
    r[6] = left[6];
    r[7] = left[7];
    r[8] = left[8];
    r[9] = right[9];
    r[10] = right[10];
    r[11] = right[11];
    //  A stick no Joy-Con has (one Joy-Con in the grip): centred.
    if(!(r[6] | r[7] | r[8]))
    {
        r[6] = 0x00; r[7] = 0x08; r[8] = 0x80;
        state.Calibrated &= (unsigned char)~1u;
    }
    if(!(r[9] | r[10] | r[11]))
    {
        r[9] = 0x00; r[10] = 0x08; r[11] = 0x80;
        state.Calibrated &= (unsigned char)~2u;
    }
    return SwitchTranslateInput(r, RXDK_PAD_MERGE_REPORT, &state, Gamepad);
}

unsigned RxdkPadOutputRefreshMs(unsigned Kind)
{
    return IsSteam(Kind) ? STEAM_HAPTIC_REFRESH_MS : 0;
}

unsigned RxdkPadBuildOutputSecond(unsigned Kind, unsigned short LeftMotor, unsigned short RightMotor,
                                  unsigned char *Buffer, unsigned BufferSize, unsigned char *ReportId)
{
    (void)LeftMotor;
    *ReportId = 0;
    return IsSteam(Kind) ? SteamBuildPulse(STEAM_HAPTIC_RIGHT, RightMotor, Buffer, BufferSize) : 0;
}

