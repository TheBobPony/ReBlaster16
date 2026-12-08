/*++

Module Name:
    common.h

Abstract:
    Shared declarations for the Sound Blaster 16 PortCls adapter driver.

--*/

#ifndef _SB16_COMMON_H_
#define _SB16_COMMON_H_

#include <portcls.h>
#include <stdunk.h>
#include <ksmedia.h>

#include "sb16hw.h"

#define SB16_POOLTAG            'X61S'

#ifndef WAVE_FORMAT_PCM
#define WAVE_FORMAT_PCM         1
#endif

#ifndef _100NS_UNITS_PER_SECOND
#define _100NS_UNITS_PER_SECOND 10000000L
#endif

#define SB16_NO_DMA             ((ULONG)-1)
#define SB16_NO_IRQ             ((ULONG)-1)

// Polled mode (no IRQ assigned): timer period and the minimum notification
// interval the wave stream uses, so the cyclic buffer outlasts timer jitter
// at the default 15.6 ms clock resolution.
#define SB16_POLL_PERIOD_MS     10
#define SB16_POLL_MIN_INTERVAL  40

#if DBG
#define SB16_DBG(x)             DbgPrint x
#else
#define SB16_DBG(x)
#endif

//
// Interface GUIDs private to this driver.
//
// {3A6E1D52-7C1F-4B5E-9E0A-2C8B5F4D1A01}
DEFINE_GUID(IID_IAdapterCommon,
    0x3a6e1d52, 0x7c1f, 0x4b5e, 0x9e, 0x0a, 0x2c, 0x8b, 0x5f, 0x4d, 0x1a, 0x01);

// {3A6E1D52-7C1F-4B5E-9E0A-2C8B5F4D1A02}
DEFINE_GUID(IID_IWaveMiniportSB16,
    0x3a6e1d52, 0x7c1f, 0x4b5e, 0x9e, 0x0a, 0x2c, 0x8b, 0x5f, 0x4d, 0x1a, 0x02);

/*****************************************************************************
 * IWaveMiniportSB16
 *
 * Lets the adapter's interrupt handler hand DMA interrupts to the wave miniport.
 */
DECLARE_INTERFACE_(IWaveMiniportSB16, IUnknown)
{
    DEFINE_ABSTRACT_UNKNOWN()

    STDMETHOD_(void, ServiceWaveISR)(THIS_ IN UCHAR InterruptStatus) PURE;
};
typedef IWaveMiniportSB16 *PWAVEMINIPORTSB16;

/*****************************************************************************
 * IAdapterCommon
 *
 * Hardware access shared by all miniports of one card.
 */
DECLARE_INTERFACE_(IAdapterCommon, IUnknown)
{
    DEFINE_ABSTRACT_UNKNOWN()

    STDMETHOD_(NTSTATUS, Init)
    (   THIS_
        IN  PRESOURCELIST   ResourceList,
        IN  PDEVICE_OBJECT  DeviceObject,
        IN  ULONG           Irq,
        IN  ULONG           Dma8,
        IN  ULONG           Dma16
    ) PURE;

    STDMETHOD_(PINTERRUPTSYNC, GetInterruptSync)(THIS) PURE;

    STDMETHOD_(void, SetWaveMiniport)(THIS_ IN PWAVEMINIPORTSB16 Miniport) PURE;

    STDMETHOD_(NTSTATUS, DspCommand)
    (   THIS_
        IN  const UCHAR *   Bytes,
        IN  ULONG           Count
    ) PURE;

    STDMETHOD_(void, MixerWrite)(THIS_ IN UCHAR Reg, IN UCHAR Value) PURE;

    STDMETHOD_(UCHAR, MixerRead)(THIS_ IN UCHAR Reg) PURE;

    STDMETHOD_(USHORT, GetDspVersion)(THIS) PURE;

    STDMETHOD_(PDEVICE_OBJECT, GetDeviceObject)(THIS) PURE;

    // Playback-only mode (QEMU's SB16 does not implement recording).
    STDMETHOD_(void, SetCaptureDisabled)(THIS_ IN BOOLEAN Disabled) PURE;
    STDMETHOD_(BOOLEAN, IsCaptureDisabled)(THIS) PURE;

    // TRUE when no interrupt is connected and a timer drives the wave port.
    STDMETHOD_(BOOLEAN, IsPolled)(THIS) PURE;
};
typedef IAdapterCommon *PADAPTERCOMMON;

//
// Object creation functions.
//
NTSTATUS
NewAdapterCommon
(
    OUT PUNKNOWN *  Unknown,
    IN  REFCLSID,
    IN  PUNKNOWN    UnknownOuter OPTIONAL,
    IN  POOL_TYPE   PoolType
);

NTSTATUS
CreateMiniportWaveCyclicSB16
(
    OUT PUNKNOWN *  Unknown,
    IN  REFCLSID,
    IN  PUNKNOWN    UnknownOuter OPTIONAL,
    IN  POOL_TYPE   PoolType
);

NTSTATUS
CreateMiniportTopologySB16
(
    OUT PUNKNOWN *  Unknown,
    IN  REFCLSID,
    IN  PUNKNOWN    UnknownOuter OPTIONAL,
    IN  POOL_TYPE   PoolType
);

//
// Pin numbers shared between the wave and topology filters (physical connections).
//
enum
{
    WAVE_PIN_RENDER_SINK = 0,   // streaming pin, data in from the audio engine
    WAVE_PIN_RENDER_SOURCE,     // bridge pin to topology
    WAVE_PIN_CAPTURE_SINK,      // bridge pin from topology
    WAVE_PIN_CAPTURE_SOURCE,    // streaming pin, data out to the audio engine
    WAVE_PIN_COUNT
};

enum
{
    TOPO_PIN_WAVEOUT_SOURCE = 0,
    TOPO_PIN_SYNTH_SOURCE,
    TOPO_PIN_CD_SOURCE,
    TOPO_PIN_LINEIN_SOURCE,
    TOPO_PIN_MIC_SOURCE,
    TOPO_PIN_LINEOUT_DEST,
    TOPO_PIN_WAVEIN_DEST,
    TOPO_PIN_COUNT
};

// Output bridge pin of the built-in PortCls FM synth miniport.
#define FMSYNTH_PIN_BRIDGE_OUT  1

#endif // _SB16_COMMON_H_
