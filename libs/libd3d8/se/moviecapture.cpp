/*
 * Portions Copyright (c) Microsoft Corporation - Xbox XDK.
 * Reworked / modified 2026 - Team Resurgent.
 * SPDX-License-Identifier: GPL-3.0-or-later
 * Team Resurgent's modifications are licensed GPL-3.0-or-later (see LICENSE.md);
 * original Microsoft-authored portions remain (c) Microsoft Corporation.
 */

/*
 * Movie capture: the D3D half of the debug monitor's 'vssnap' movie commands.
 * Rebuilt from the behaviour of the retail 5849 library.
 *
 * The monitor asks for a capture through m_dwOpcode; from then on every Swap
 * scales the frame that was just presented into one contiguous buffer.  The
 * buffer is either handed to the monitor straight away, or written to a cache
 * file on the hard disk and read back once the capture has ended.
 */

#include "precomp.hpp"
#include "dm.h"

#ifndef STARTUPANIMATION

#undef DeleteFile

namespace D3D
{

// Arguments of MOVIE_BEGINREQ, passed through the snapshot buffer pointer.
// (Two more follow: tool flags and a debug marker; neither is used here.)

struct MovieArgs
{
    DWORD Flags;            // MOVIE_* below
    DWORD Interval;         // least time between two frames, in milliseconds
};

#define MOVIE_SCALE_MASK        0x00000003  // size divided by 1, 2, 4 or 8
#define MOVIE_32BPP             0x00000004  // X8R8G8B8, otherwise X1R5G5B5
#define MOVIE_FLIP_SHIFT        4           // present interval override
#define MOVIE_FLIP_MASK         0x00000007
#define MOVIE_CACHE             0x00000080  // go through the cache file

// Every frame is sent as this header followed by the pixels, top row first.
// The host tool relies on the layout.

struct MovieFrame
{
    LARGE_INTEGER Time;
    LARGE_INTEGER Frequency;
    DWORD Reserved[2];
    LONG Count;             // live: index of the frame; cached: frames left
    DWORD Reserved2[9];
};

#define MOVIE_HEADER_SIZE       0x40

// What the monitor sends before the first frame: a BITMAPINFOHEADER, with the 
// pitch in its last field.

struct MovieFormat
{
    DWORD Size;
    LONG Width;
    LONG Height;
    WORD Planes;
    WORD BitCount;          // 24 stands for X8R8G8B8
    DWORD Compression;
    DWORD ImageSize;        // of a whole frame, header included
    LONG XPelsPerMeter;
    LONG YPelsPerMeter;
    DWORD ColorsUsed;
    DWORD Pitch;
};

C_ASSERT(sizeof(MovieFrame) == MOVIE_HEADER_SIZE);
C_ASSERT(sizeof(MovieFormat) == 40);

#define MOVIE_SECTOR_SIZE       512
#define MOVIE_FRAME_TIMEOUT     10000       // ms the host may take for a frame
#define MOVIE_FILE_TIMEOUT      1000        // ms a disk transfer may take
#define MOVIE_MAX_CACHE         0x40000000

enum MovieState { MovieOff, MovieRecording, MovieReading };

static MovieState g_MovieState;
static MovieFrame* g_pMovieFrame;
static MovieFormat g_MovieFormat;
static DWORD g_MovieFlags;
static DWORD g_MovieWidth, g_MovieHeight;
static DWORD g_MovieFileSize;               // frame size in whole sectors
static LONG g_MovieFrames;
static LONGLONG g_MovieInterval, g_MovieLastTime;
static HANDLE g_hMovieFile;
static LARGE_INTEGER g_MovieOffset;
static IO_STATUS_BLOCK g_MovieIosb;

// Flags for the flip command, with MOVIE_FLIP_OVERRIDE set when they apply.

DWORD g_MovieFlip;

//------------------------------------------------------------------------------
// MovieOpenFile

static NTSTATUS MovieOpenFile(
    ACCESS_MASK Access,
    ULONG Disposition,
    ULONG Options)
{
    static CHAR Name[] = "\\Device\\Harddisk0\\Partition1\\devkit\\xbmovie.dat";

    OBJECT_STRING path;
    OBJECT_ATTRIBUTES attributes;

    path.Buffer = Name;
    path.Length = sizeof(Name) - 1;
    path.MaximumLength = sizeof(Name);

    InitializeObjectAttributes(&attributes, &path, OBJ_CASE_INSENSITIVE, NULL, NULL);

    g_MovieOffset.QuadPart = 0;

    NTSTATUS status = NtCreateFile(&g_hMovieFile,
                                   Access | SYNCHRONIZE | DELETE,
                                   &attributes,
                                   &g_MovieIosb,
                                   NULL,
                                   0,
                                   0,
                                   Disposition,
                                   Options | FILE_NO_INTERMEDIATE_BUFFERING);
    if (!NT_SUCCESS(status))
    {
        g_hMovieFile = NULL;
    }

    return status;
}

//------------------------------------------------------------------------------
// MovieCloseFile

static VOID MovieCloseFile(
    BOOL Delete)
{
    if (g_hMovieFile == NULL)
        return;

    if (Delete)
    {
        FILE_DISPOSITION_INFORMATION disposition;
        IO_STATUS_BLOCK iosb;

        disposition.DeleteFile = TRUE;
        NtSetInformationFile(g_hMovieFile, &iosb, &disposition, 
                             sizeof(disposition), FileDispositionInformation);
    }

    NtClose(g_hMovieFile);
    g_hMovieFile = NULL;
}

//------------------------------------------------------------------------------
// MovieCreateCache
//
// Creates the cache file at the size it may grow to, so that recording doesn't 
// have to allocate disk space for every frame.

static NTSTATUS MovieCreateCache()
{
    NTSTATUS status = MovieOpenFile(GENERIC_WRITE, FILE_SUPERSEDE, 
                                    FILE_NON_DIRECTORY_FILE);
    if (!NT_SUCCESS(status))
        return status;

    FILE_FS_SIZE_INFORMATION space;
    FILE_END_OF_FILE_INFORMATION end;
    IO_STATUS_BLOCK iosb;

    if (NT_SUCCESS(NtQueryVolumeInformationFile(g_hMovieFile, &iosb, &space, 
                                    sizeof(space), FileFsSizeInformation)))
    {
        end.EndOfFile.QuadPart = space.AvailableAllocationUnits.QuadPart
                               * space.SectorsPerAllocationUnit
                               * space.BytesPerSector;

        if (end.EndOfFile.QuadPart > MOVIE_MAX_CACHE)
            end.EndOfFile.QuadPart = MOVIE_MAX_CACHE;

        NtSetInformationFile(g_hMovieFile, &iosb, &end, sizeof(end), 
                             FileEndOfFileInformation);
    }

    return status;
}

//------------------------------------------------------------------------------
// MovieWaitForFile
//
// Waits for the disk transfer that was started last.

static BOOL MovieWaitForFile()
{
    if (WaitForSingleObject(g_hMovieFile, MOVIE_FILE_TIMEOUT) == WAIT_TIMEOUT)
    {
        DXGRIP("Movie capture - disk transfer timed out.");
        return FALSE;
    }

    return TRUE;
}

//------------------------------------------------------------------------------
// MovieFreeBuffer

static VOID MovieFreeBuffer()
{
    if (g_pMovieFrame != NULL)
    {
        FreeContiguousMemory(g_pMovieFrame);
        g_pMovieFrame = NULL;
    }
}

//------------------------------------------------------------------------------
// MovieFlipOverride
//
// Translates the requested present interval into flags for the flip command.
// Only the command changes: which flip counters are used still follows the 
// interval the title was created with, so that they always stay in step.  A 
// title that never synchronizes doesn't use the counters, and is left alone.

static DWORD MovieFlipOverride(
    DWORD Selection)
{
    static const BYTE Flips[] =
    {
        0,                          // no override
        1,                          // D3DPRESENT_INTERVAL_ONE
        2,                          // D3DPRESENT_INTERVAL_TWO
        3,                          // D3DPRESENT_INTERVAL_THREE
        NVX_FLIP_IMMEDIATE,         // D3DPRESENT_INTERVAL_IMMEDIATE
        NVX_FLIP_IMMEDIATE | 1,     // D3DPRESENT_INTERVAL_ONE_OR_IMMEDIATE
        NVX_FLIP_IMMEDIATE | 2,     // D3DPRESENT_INTERVAL_TWO_OR_IMMEDIATE
        NVX_FLIP_IMMEDIATE | 3,     // D3DPRESENT_INTERVAL_THREE_OR_IMMEDIATE
    };

    if ((Selection == 0) || 
        (g_pDevice->m_PresentationInterval == D3DPRESENT_INTERVAL_IMMEDIATE))
    {
        return 0;
    }

    return MOVIE_FLIP_OVERRIDE | Flips[Selection];
}

//------------------------------------------------------------------------------
// MovieInitSurface
//
// Describes the pixels behind the frame header as a render target.  Returns
// the size of the pixels.

static DWORD MovieInitSurface(
    D3DSurface* pSurface,
    DWORD Data)
{
    D3DFORMAT format = (g_MovieFlags & MOVIE_32BPP) 
                            ? D3DFMT_LIN_X8R8G8B8 : D3DFMT_LIN_X1R5G5B5;

    PixelJar::EncodeFormat(g_MovieWidth, g_MovieHeight, 1, 1, format, 0, 
                           false, false, &pSurface->Format, &pSurface->Size);

    pSurface->Common = D3DCOMMON_TYPE_SURFACE | 1;
    pSurface->Data = Data;
    pSurface->Lock = 0;
    pSurface->Parent = NULL;

    return PixelJar::GetPitch(pSurface) * g_MovieHeight;
}

//------------------------------------------------------------------------------
// MovieBegin
//
// Returns the reply for the monitor.

static DWORD MovieBegin(
    const MovieArgs* pArgs)
{
    CDevice* pDevice = g_pDevice;
    LARGE_INTEGER frequency;
    D3DSurface surface;

    // Clean up behind a host that went away without ending its capture:

    MovieCloseFile(TRUE);
    MovieFreeBuffer();

    g_MovieState = MovieOff;
    g_MovieFlags = pArgs->Flags;
    g_MovieFrames = 0;
    g_MovieLastTime = 0;

    QueryPerformanceFrequency(&frequency);
    g_MovieInterval = frequency.QuadPart * pArgs->Interval / 1000;

    DWORD shift = g_MovieFlags & MOVIE_SCALE_MASK;

    g_MovieWidth = PixelJar::GetWidth(pDevice->m_pFrameBuffer[1]) >> shift;
    g_MovieHeight = PixelJar::GetHeight(pDevice->m_pFrameBuffer[1]) >> shift;

    DWORD size = MovieInitSurface(&surface, 0) + MOVIE_HEADER_SIZE;

    g_MovieFileSize = (size + MOVIE_SECTOR_SIZE - 1) & ~(MOVIE_SECTOR_SIZE - 1);

    g_pMovieFrame = (MovieFrame*) AllocateContiguousMemory(g_MovieFileSize, 
                                                           D3DTILE_ALIGNMENT);
    if (g_pMovieFrame == NULL)
    {
        pDevice->m_pShaderCaptureBuffer = NULL;
        return MOVIE_ERROR | 3;
    }

    if ((g_MovieFlags & MOVIE_CACHE) && !NT_SUCCESS(MovieCreateCache()))
    {
        DXGRIP("Movie capture - can't create the cache file.");
        MovieFreeBuffer();
        pDevice->m_pShaderCaptureBuffer = NULL;
        return MOVIE_ERROR | 4;
    }

    // The format has its own storage because the monitor may still be sending
    // it when the first frame gets written:

    MovieFormat* pFormat = &g_MovieFormat;

    memset(pFormat, 0, sizeof(MovieFormat));
    pFormat->Size = sizeof(MovieFormat);
    pFormat->Width = g_MovieWidth;
    pFormat->Height = g_MovieHeight;
    pFormat->Planes = 1;
    pFormat->BitCount = (g_MovieFlags & MOVIE_32BPP) ? 24 : 16;
    pFormat->ImageSize = size;
    pFormat->Pitch = PixelJar::GetPitch(&surface);

    pDevice->m_pShaderCaptureBuffer = (DWORD*) pFormat;

    g_MovieFlip = MovieFlipOverride((g_MovieFlags >> MOVIE_FLIP_SHIFT) 
                                                  & MOVIE_FLIP_MASK);
    g_MovieState = MovieRecording;

    return MOVIE_BEGINACK;
}

//------------------------------------------------------------------------------
// MovieEnd

static DWORD MovieEnd()
{
    MovieCloseFile(TRUE);
    MovieFreeBuffer();

    g_pDevice->m_pShaderCaptureBuffer = NULL;
    g_MovieFlip = 0;
    g_MovieState = MovieOff;

    return MOVIE_ENDACK;
}

//------------------------------------------------------------------------------
// MovieBeginRead
//
// Ends the recording and starts to play back the cache file.

static DWORD MovieBeginRead()
{
    g_MovieFlip = 0;
    g_MovieState = MovieOff;

    if (g_hMovieFile == NULL)
        return MOVIE_ERROR | 4;

    // The last frame is lost if it didn't make it to the disk:

    if (!MovieWaitForFile() && (g_MovieFrames > 0))
        g_MovieFrames--;

    MovieCloseFile(FALSE);

    if (!NT_SUCCESS(MovieOpenFile(GENERIC_READ, FILE_OPEN, FILE_SEQUENTIAL_ONLY)))
    {
        DXGRIP("Movie capture - can't reopen the cache file.");
        return MOVIE_ERROR | 4;
    }

    g_MovieState = MovieReading;

    return MOVIE_READACK;
}

//------------------------------------------------------------------------------
// MovieSendFrame
//
// Offers the buffer to the monitor and holds up the title until the host has
// asked for it.  Gives up on the capture when the host stays away.

static VOID MovieSendFrame()
{
    volatile DWORD* pOpcode = &g_pDevice->m_dwOpcode;

    // Don't lose a request that came in while the frame was prepared:

    if (*pOpcode != MOVIE_IDLE)
        return;

    g_pDevice->m_pShaderCaptureBuffer = (DWORD*) g_pMovieFrame;

    if (InterlockedCompareExchange((LONG*) pOpcode, MOVIE_FRAMEREADY, 
                                   MOVIE_IDLE) != MOVIE_IDLE)
    {
        return;
    }

    DWORD start = GetTickCount();

    while (GetTickCount() - start < MOVIE_FRAME_TIMEOUT)
    {
        Sleep(1);

        if (*pOpcode != MOVIE_FRAMEREADY)
        {
            g_MovieFrames += (g_MovieState == MovieRecording);
            return;
        }
    }

    if (InterlockedCompareExchange((LONG*) pOpcode, MOVIE_IDLE, 
                                   MOVIE_FRAMEREADY) == MOVIE_FRAMEREADY)
    {
        g_MovieFlip = 0;
        g_MovieState = MovieOff;
    }
}

//------------------------------------------------------------------------------
// MovieReadFrame

static VOID MovieReadFrame()
{
    LONG left = 0;

    if (g_MovieFrames > 0)
    {
        NTSTATUS status = NtReadFile(g_hMovieFile, NULL, NULL, NULL, 
                                     &g_MovieIosb, g_pMovieFrame, 
                                     g_MovieFileSize, &g_MovieOffset);

        if (NT_SUCCESS(status))
        {
            if (!MovieWaitForFile())
                return;

            g_MovieOffset.QuadPart += g_MovieFileSize;
            left = --g_MovieFrames;
        }
    }

    g_pMovieFrame->Count = left;

    MovieSendFrame();
}

//------------------------------------------------------------------------------
// MovieRecordFrame

static VOID MovieRecordFrame()
{
    CDevice* pDevice = g_pDevice;
    LARGE_INTEGER now;

    QueryPerformanceCounter(&now);

    if ((g_MovieLastTime != 0) && 
        (now.QuadPart - g_MovieLastTime < g_MovieInterval))
    {
        return;
    }

    g_MovieLastTime = now.QuadPart;

    // The buffer is still in use while the previous frame goes to the disk:

    if ((g_hMovieFile != NULL) && !MovieWaitForFile())
        return;

    // Copy the frame that was just presented:

    D3DSurface surface;

    MovieInitSurface(&surface, 
                     GetGPUAddress((BYTE*) g_pMovieFrame + MOVIE_HEADER_SIZE));

    SwapCopyScaled(&surface, 
                   (FLOAT) (1 << (g_MovieFlags & MOVIE_SCALE_MASK)), 
                   pDevice->m_pFrameBuffer[1]);

    D3DDevice_BlockUntilIdle();

    // Emulators only bring a render target back to memory once the CPU looks at
    // it, and a transfer to the disk doesn't count:

    *(volatile DWORD*) ((BYTE*) g_pMovieFrame + MOVIE_HEADER_SIZE);

    memset(g_pMovieFrame, 0, MOVIE_HEADER_SIZE);
    QueryPerformanceCounter(&g_pMovieFrame->Time);
    QueryPerformanceFrequency(&g_pMovieFrame->Frequency);
    g_pMovieFrame->Count = g_MovieFrames;

    if (g_hMovieFile != NULL)
    {
        NTSTATUS status = NtWriteFile(g_hMovieFile, NULL, NULL, NULL, 
                                      &g_MovieIosb, g_pMovieFrame, 
                                      g_MovieFileSize, &g_MovieOffset);

        if (NT_SUCCESS(status))
        {
            g_MovieOffset.QuadPart += g_MovieFileSize;
            g_MovieFrames++;
        }
    }
    else
    {
        MovieSendFrame();
    }
}

//------------------------------------------------------------------------------
// HandleMovieCapture
//
// Called at the end of every Swap that completes a frame.

VOID HandleMovieCapture()
{
    CDevice* pDevice = g_pDevice;
    volatile DWORD* pOpcode = &pDevice->m_dwOpcode;
    DWORD start;

    switch (*pOpcode & 0xff000000)
    {
    case MOVIE_BEGINREQ:

        // The monitor sets the opcode just before the arguments:

        if (pDevice->m_pShaderCaptureBuffer == NULL)
            return;

        *pOpcode = MovieBegin((MovieArgs*) pDevice->m_pShaderCaptureBuffer);
        return;

    case MOVIE_ENDREQ:
        *pOpcode = MovieEnd();
        return;

    case MOVIE_READREQ:
        *pOpcode = MovieBeginRead();
        return;

    case MOVIE_SENDING:

        // The monitor is still sending the previous frame:

        start = GetTickCount();

        while (*pOpcode == MOVIE_SENDING)
        {
            if (GetTickCount() - start >= MOVIE_FRAME_TIMEOUT)
                return;

            Sleep(1);
        }
        if (*pOpcode != MOVIE_IDLE)
            return;
        break;

    case MOVIE_IDLE:
        break;

    default:
        return;
    }

    if (g_MovieState == MovieRecording)
        MovieRecordFrame();
    else if (g_MovieState == MovieReading)
        MovieReadFrame();
}

} // end namespace

#endif // !STARTUPANIMATION
