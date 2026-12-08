/*++

Module Name:
    minwave.cpp

Abstract:
    WaveCyclic miniport for the Sound Blaster 16 DSP. Uses ISA slave DMA in
    auto-init mode with an interrupt every half buffer.

    8-bit samples use the low (8-bit) DMA channel, 16-bit samples use the high
    (16-bit) channel. With both channels present, one 16-bit stream and one
    8-bit stream can run at the same time (one render, one capture).

--*/

#include "common.h"
#include "dmachan.h"

#define DMA_BUFFER_SIZE         0x8000  // 32 KB per channel
#define MIN_SAMPLE_RATE         5000
#define MAX_SAMPLE_RATE         44100
#define MAX_DMA_CHANNELS        2

class CMiniportWaveCyclicSB16;

/*****************************************************************************
 * Stream class
 */
class CMiniportWaveCyclicStreamSB16 :
    public IMiniportWaveCyclicStream,
    public CUnknown
{
private:
    CMiniportWaveCyclicSB16 *   m_Miniport;
    CDmaChannelSB16 *           m_DmaChannel;
    ULONG                       m_DmaIndex;
    BOOLEAN                     m_Capture;
    BOOLEAN                     m_16Bit;
    BOOLEAN                     m_Stereo;
    ULONG                       m_SampleRate;
    ULONG                       m_BlockAlign;
    ULONG                       m_NotificationInterval;
    KSSTATE                     m_State;
    BOOLEAN                     m_HwRunning;
    BOOLEAN                     m_HwPaused;
    ULONG                       m_LastPosition;

    NTSTATUS StartHardware(void);
    void     StopHardware(void);
    ULONG    ComputeFraming(void);

public:
    DECLARE_STD_UNKNOWN();
    DEFINE_STD_CONSTRUCTOR(CMiniportWaveCyclicStreamSB16);
    ~CMiniportWaveCyclicStreamSB16();

    NTSTATUS Init
    (
        IN  CMiniportWaveCyclicSB16 *   Miniport,
        IN  ULONG                       DmaIndex,
        IN  BOOLEAN                     Capture,
        IN  PKSDATAFORMAT               DataFormat
    );

    IMP_IMiniportWaveCyclicStream;
};

/*****************************************************************************
 * Miniport class
 */
class CMiniportWaveCyclicSB16 :
    public IMiniportWaveCyclic,
    public IWaveMiniportSB16,
    public CUnknown
{
private:
    PPORTWAVECYCLIC     m_Port;
    PADAPTERCOMMON      m_AdapterCommon;
    PSERVICEGROUP       m_ServiceGroup;
    CDmaChannelSB16 *   m_DmaChannel[MAX_DMA_CHANNELS];
    ULONG               m_DmaCount;
    ULONG               m_Dma16Index;
    LONG                m_DmaBusy[MAX_DMA_CHANNELS];

    friend class CMiniportWaveCyclicStreamSB16;

public:
    DECLARE_STD_UNKNOWN();
    DEFINE_STD_CONSTRUCTOR(CMiniportWaveCyclicSB16);
    ~CMiniportWaveCyclicSB16();

    IMP_IMiniportWaveCyclic;

    // IWaveMiniportSB16
    STDMETHODIMP_(void) ServiceWaveISR(IN UCHAR InterruptStatus);

    static NTSTATUS ValidateFormat
    (
        IN  PKSDATAFORMAT   Format,
        OUT PULONG          SampleRate,
        OUT PUSHORT         BitsPerSample,
        OUT PUSHORT         Channels
    );
};

/*****************************************************************************
 * Filter description
 */
static KSDATARANGE_AUDIO PinDataRangesStream[] =
{
    {
        {
            sizeof(KSDATARANGE_AUDIO),
            0,
            0,
            0,
            STATICGUIDOF(KSDATAFORMAT_TYPE_AUDIO),
            STATICGUIDOF(KSDATAFORMAT_SUBTYPE_PCM),
            STATICGUIDOF(KSDATAFORMAT_SPECIFIER_WAVEFORMATEX)
        },
        2,                  // MaximumChannels
        8,                  // MinimumBitsPerSample
        16,                 // MaximumBitsPerSample
        MIN_SAMPLE_RATE,    // MinimumSampleFrequency
        MAX_SAMPLE_RATE     // MaximumSampleFrequency
    }
};

static PKSDATARANGE PinDataRangePointersStream[] =
{
    PKSDATARANGE(&PinDataRangesStream[0])
};

static KSDATARANGE PinDataRangesBridge[] =
{
    {
        sizeof(KSDATARANGE),
        0,
        0,
        0,
        STATICGUIDOF(KSDATAFORMAT_TYPE_AUDIO),
        STATICGUIDOF(KSDATAFORMAT_SUBTYPE_ANALOG),
        STATICGUIDOF(KSDATAFORMAT_SPECIFIER_NONE)
    }
};

static PKSDATARANGE PinDataRangePointersBridge[] =
{
    &PinDataRangesBridge[0]
};

static PCPIN_DESCRIPTOR WavePins[WAVE_PIN_COUNT] =
{
    // WAVE_PIN_RENDER_SINK
    {
        1, 1, 0,
        NULL,
        {
            0, NULL,
            0, NULL,
            SIZEOF_ARRAY(PinDataRangePointersStream),
            PinDataRangePointersStream,
            KSPIN_DATAFLOW_IN,
            KSPIN_COMMUNICATION_SINK,
            &KSCATEGORY_AUDIO,
            NULL,
            0
        }
    },
    // WAVE_PIN_RENDER_SOURCE
    {
        0, 0, 0,
        NULL,
        {
            0, NULL,
            0, NULL,
            SIZEOF_ARRAY(PinDataRangePointersBridge),
            PinDataRangePointersBridge,
            KSPIN_DATAFLOW_OUT,
            KSPIN_COMMUNICATION_NONE,
            &KSCATEGORY_AUDIO,
            NULL,
            0
        }
    },
    // WAVE_PIN_CAPTURE_SINK
    {
        0, 0, 0,
        NULL,
        {
            0, NULL,
            0, NULL,
            SIZEOF_ARRAY(PinDataRangePointersBridge),
            PinDataRangePointersBridge,
            KSPIN_DATAFLOW_IN,
            KSPIN_COMMUNICATION_NONE,
            &KSCATEGORY_AUDIO,
            NULL,
            0
        }
    },
    // WAVE_PIN_CAPTURE_SOURCE
    {
        1, 1, 0,
        NULL,
        {
            0, NULL,
            0, NULL,
            SIZEOF_ARRAY(PinDataRangePointersStream),
            PinDataRangePointersStream,
            KSPIN_DATAFLOW_OUT,
            KSPIN_COMMUNICATION_SINK,
            &PINNAME_CAPTURE,
            &KSAUDFNAME_RECORDING_CONTROL,
            0
        }
    }
};

enum
{
    WAVE_NODE_DAC = 0,
    WAVE_NODE_ADC
};

static PCNODE_DESCRIPTOR WaveNodes[] =
{
    { 0, NULL, &KSNODETYPE_DAC, NULL },
    { 0, NULL, &KSNODETYPE_ADC, NULL }
};

static PCCONNECTION_DESCRIPTOR WaveConnections[] =
{
    { PCFILTER_NODE,  WAVE_PIN_RENDER_SINK,  WAVE_NODE_DAC,  1 },
    { WAVE_NODE_DAC,  0,                     PCFILTER_NODE,  WAVE_PIN_RENDER_SOURCE },
    { PCFILTER_NODE,  WAVE_PIN_CAPTURE_SINK, WAVE_NODE_ADC,  1 },
    { WAVE_NODE_ADC,  0,                     PCFILTER_NODE,  WAVE_PIN_CAPTURE_SOURCE }
};

static GUID WaveCategories[] =
{
    STATICGUIDOF(KSCATEGORY_AUDIO),
    STATICGUIDOF(KSCATEGORY_RENDER),
    STATICGUIDOF(KSCATEGORY_CAPTURE)
};

// Playback-only variant: the render pins, the DAC node and its two connections
// come first in the tables above, so the same arrays are reused with smaller counts.
static GUID WaveCategoriesRenderOnly[] =
{
    STATICGUIDOF(KSCATEGORY_AUDIO),
    STATICGUIDOF(KSCATEGORY_RENDER)
};

static PCFILTER_DESCRIPTOR WaveFilterDescriptorRenderOnly =
{
    0,
    NULL,
    sizeof(PCPIN_DESCRIPTOR),
    WAVE_PIN_RENDER_SOURCE + 1,
    WavePins,
    sizeof(PCNODE_DESCRIPTOR),
    WAVE_NODE_DAC + 1,
    WaveNodes,
    2,
    WaveConnections,
    SIZEOF_ARRAY(WaveCategoriesRenderOnly),
    WaveCategoriesRenderOnly
};

static PCFILTER_DESCRIPTOR WaveFilterDescriptor =
{
    0,                                  // Version
    NULL,                               // AutomationTable
    sizeof(PCPIN_DESCRIPTOR),
    SIZEOF_ARRAY(WavePins),
    WavePins,
    sizeof(PCNODE_DESCRIPTOR),
    SIZEOF_ARRAY(WaveNodes),
    WaveNodes,
    SIZEOF_ARRAY(WaveConnections),
    WaveConnections,
    SIZEOF_ARRAY(WaveCategories),
    WaveCategories
};

/*****************************************************************************
 * CreateMiniportWaveCyclicSB16
 */
NTSTATUS
CreateMiniportWaveCyclicSB16
(
    OUT PUNKNOWN *  Unknown,
    IN  REFCLSID,
    IN  PUNKNOWN    UnknownOuter OPTIONAL,
    IN  POOL_TYPE   PoolType
)
{
    STD_CREATE_BODY_WITH_TAG_(CMiniportWaveCyclicSB16, Unknown, UnknownOuter, PoolType, SB16_POOLTAG, PMINIPORTWAVECYCLIC);
}

/*****************************************************************************
 * CMiniportWaveCyclicSB16
 */
CMiniportWaveCyclicSB16::~CMiniportWaveCyclicSB16()
{
    if (m_AdapterCommon)
    {
        m_AdapterCommon->SetWaveMiniport(NULL);
        m_AdapterCommon->Release();
        m_AdapterCommon = NULL;
    }
    for (ULONG i = 0; i < MAX_DMA_CHANNELS; i++)
    {
        if (m_DmaChannel[i])
        {
            PDMACHANNEL(m_DmaChannel[i])->Release();
            m_DmaChannel[i] = NULL;
        }
    }
    if (m_ServiceGroup)
    {
        m_ServiceGroup->Release();
        m_ServiceGroup = NULL;
    }
    if (m_Port)
    {
        m_Port->Release();
        m_Port = NULL;
    }
}

STDMETHODIMP_(NTSTATUS)
CMiniportWaveCyclicSB16::NonDelegatingQueryInterface
(
    IN  REFIID  Interface,
    OUT PVOID * Object
)
{
    if (IsEqualGUIDAligned(Interface, IID_IUnknown))
    {
        *Object = PVOID(PUNKNOWN(PMINIPORTWAVECYCLIC(this)));
    }
    else if (IsEqualGUIDAligned(Interface, IID_IMiniport))
    {
        *Object = PVOID(PMINIPORT(PMINIPORTWAVECYCLIC(this)));
    }
    else if (IsEqualGUIDAligned(Interface, IID_IMiniportWaveCyclic))
    {
        *Object = PVOID(PMINIPORTWAVECYCLIC(this));
    }
    else if (IsEqualGUIDAligned(Interface, IID_IWaveMiniportSB16))
    {
        *Object = PVOID(PWAVEMINIPORTSB16(this));
    }
    else
    {
        *Object = NULL;
        return STATUS_INVALID_PARAMETER;
    }

    // Every interface starts with the IUnknown methods.
    PUNKNOWN(*Object)->AddRef();
    return STATUS_SUCCESS;
}

STDMETHODIMP_(NTSTATUS)
CMiniportWaveCyclicSB16::GetDescription
(
    OUT PPCFILTER_DESCRIPTOR * OutFilterDescriptor
)
{
    if (m_AdapterCommon && m_AdapterCommon->IsCaptureDisabled())
    {
        *OutFilterDescriptor = &WaveFilterDescriptorRenderOnly;
    }
    else
    {
        *OutFilterDescriptor = &WaveFilterDescriptor;
    }
    return STATUS_SUCCESS;
}

STDMETHODIMP_(NTSTATUS)
CMiniportWaveCyclicSB16::DataRangeIntersection
(
    IN  ULONG           PinId,
    IN  PKSDATARANGE    DataRange,
    IN  PKSDATARANGE    MatchingDataRange,
    IN  ULONG           OutputBufferLength,
    OUT PVOID           ResultantFormat OPTIONAL,
    OUT PULONG          ResultantFormatLength
)
{
    UNREFERENCED_PARAMETER(PinId);
    UNREFERENCED_PARAMETER(DataRange);
    UNREFERENCED_PARAMETER(MatchingDataRange);
    UNREFERENCED_PARAMETER(OutputBufferLength);
    UNREFERENCED_PARAMETER(ResultantFormat);
    UNREFERENCED_PARAMETER(ResultantFormatLength);

    // Let PortCls use its default intersection handler.
    return STATUS_NOT_IMPLEMENTED;
}

STDMETHODIMP_(NTSTATUS)
CMiniportWaveCyclicSB16::Init
(
    IN  PUNKNOWN        UnknownAdapter,
    IN  PRESOURCELIST   ResourceList,
    IN  PPORTWAVECYCLIC Port
)
{
    NTSTATUS ntStatus;

    m_Port = Port;
    m_Port->AddRef();

    ntStatus = UnknownAdapter->QueryInterface(IID_IAdapterCommon, (PVOID *)&m_AdapterCommon);
    if (!NT_SUCCESS(ntStatus))
    {
        return ntStatus;
    }

    ntStatus = PcNewServiceGroup(&m_ServiceGroup, NULL);
    if (!NT_SUCCESS(ntStatus))
    {
        return ntStatus;
    }

    // DMA resources in the wave sublist: [0] = 8-bit channel, [1] = 16-bit channel (optional).
    m_DmaCount = ResourceList->NumberOfDmas();
    if (m_DmaCount == 0)
    {
        return STATUS_DEVICE_CONFIGURATION_ERROR;
    }
    if (m_DmaCount > MAX_DMA_CHANNELS)
    {
        m_DmaCount = MAX_DMA_CHANNELS;
    }

    for (ULONG i = 0; i < m_DmaCount; i++)
    {
        PCM_PARTIAL_RESOURCE_DESCRIPTOR desc = ResourceList->FindUntranslatedDma(i);
        if (!desc)
        {
            return STATUS_DEVICE_CONFIGURATION_ERROR;
        }

        m_DmaChannel[i] = new(NonPagedPool, SB16_POOLTAG) CDmaChannelSB16(NULL);
        if (!m_DmaChannel[i])
        {
            return STATUS_INSUFFICIENT_RESOURCES;
        }
        PDMACHANNEL(m_DmaChannel[i])->AddRef();

        ntStatus = m_DmaChannel[i]->Init(m_AdapterCommon->GetDeviceObject(),
                                         desc->u.Dma.Channel,
                                         DMA_BUFFER_SIZE);
        if (NT_SUCCESS(ntStatus))
        {
            ntStatus = m_DmaChannel[i]->AllocateBuffer(DMA_BUFFER_SIZE, NULL);
        }
        if (!NT_SUCCESS(ntStatus))
        {
            SB16_DBG(("sb16vx: DMA channel %u setup failed 0x%08x\n", i, ntStatus));
            return ntStatus;
        }
    }

    // Without a 16-bit channel the DSP moves 16-bit data over the 8-bit channel.
    m_Dma16Index = (m_DmaCount > 1) ? 1 : 0;

    m_AdapterCommon->SetWaveMiniport(PWAVEMINIPORTSB16(this));

    return STATUS_SUCCESS;
}

NTSTATUS
CMiniportWaveCyclicSB16::ValidateFormat
(
    IN  PKSDATAFORMAT   Format,
    OUT PULONG          SampleRate,
    OUT PUSHORT         BitsPerSample,
    OUT PUSHORT         Channels
)
{
    if (Format->FormatSize < sizeof(KSDATAFORMAT_WAVEFORMATEX))
    {
        return STATUS_INVALID_PARAMETER;
    }
    if (!IsEqualGUIDAligned(Format->MajorFormat, KSDATAFORMAT_TYPE_AUDIO) ||
        !IsEqualGUIDAligned(Format->Specifier, KSDATAFORMAT_SPECIFIER_WAVEFORMATEX))
    {
        return STATUS_INVALID_PARAMETER;
    }

    PWAVEFORMATEX wfx = (PWAVEFORMATEX)(Format + 1);

    if (wfx->wFormatTag == WAVE_FORMAT_PCM)
    {
        if (!IsEqualGUIDAligned(Format->SubFormat, KSDATAFORMAT_SUBTYPE_PCM))
        {
            return STATUS_INVALID_PARAMETER;
        }
    }
    else if (wfx->wFormatTag == WAVE_FORMAT_EXTENSIBLE)
    {
        if (Format->FormatSize < sizeof(KSDATAFORMAT) + sizeof(WAVEFORMATEXTENSIBLE))
        {
            return STATUS_INVALID_PARAMETER;
        }
        PWAVEFORMATEXTENSIBLE wfxt = (PWAVEFORMATEXTENSIBLE)wfx;
        if (!IsEqualGUIDAligned(wfxt->SubFormat, KSDATAFORMAT_SUBTYPE_PCM) ||
            wfxt->Samples.wValidBitsPerSample != wfx->wBitsPerSample)
        {
            return STATUS_INVALID_PARAMETER;
        }
    }
    else
    {
        return STATUS_INVALID_PARAMETER;
    }

    if ((wfx->nChannels != 1 && wfx->nChannels != 2) ||
        (wfx->wBitsPerSample != 8 && wfx->wBitsPerSample != 16) ||
        wfx->nSamplesPerSec < MIN_SAMPLE_RATE ||
        wfx->nSamplesPerSec > MAX_SAMPLE_RATE ||
        wfx->nBlockAlign != wfx->nChannels * wfx->wBitsPerSample / 8 ||
        wfx->nAvgBytesPerSec != wfx->nSamplesPerSec * wfx->nBlockAlign)
    {
        return STATUS_INVALID_PARAMETER;
    }

    *SampleRate    = wfx->nSamplesPerSec;
    *BitsPerSample = wfx->wBitsPerSample;
    *Channels      = wfx->nChannels;
    return STATUS_SUCCESS;
}

STDMETHODIMP_(NTSTATUS)
CMiniportWaveCyclicSB16::NewStream
(
    OUT PMINIPORTWAVECYCLICSTREAM * OutStream,
    IN  PUNKNOWN                    OuterUnknown OPTIONAL,
    IN  POOL_TYPE                   PoolType,
    IN  ULONG                       Pin,
    IN  BOOLEAN                     Capture,
    IN  PKSDATAFORMAT               DataFormat,
    OUT PDMACHANNEL *               OutDmaChannel,
    OUT PSERVICEGROUP *             OutServiceGroup
)
{
    NTSTATUS ntStatus;
    ULONG    rate;
    USHORT   bits, channels;

    UNREFERENCED_PARAMETER(Pin);

    ntStatus = ValidateFormat(DataFormat, &rate, &bits, &channels);
    if (!NT_SUCCESS(ntStatus))
    {
        return ntStatus;
    }

    ULONG dmaIndex = (bits == 16) ? m_Dma16Index : 0;

    if (InterlockedCompareExchange(&m_DmaBusy[dmaIndex], 1, 0) != 0)
    {
        // The DMA channel for this sample size is used by the other direction.
        return STATUS_INSUFFICIENT_RESOURCES;
    }

    CMiniportWaveCyclicStreamSB16 *stream =
        new(PoolType, SB16_POOLTAG) CMiniportWaveCyclicStreamSB16(OuterUnknown);

    if (!stream)
    {
        InterlockedExchange(&m_DmaBusy[dmaIndex], 0);
        return STATUS_INSUFFICIENT_RESOURCES;
    }

    stream->AddRef();

    // From here on the stream owns the busy flag and releases it in its destructor.
    ntStatus = stream->Init(this, dmaIndex, Capture, DataFormat);

    if (NT_SUCCESS(ntStatus))
    {
        *OutStream = PMINIPORTWAVECYCLICSTREAM(stream);
        (*OutStream)->AddRef();

        *OutDmaChannel = PDMACHANNEL(m_DmaChannel[dmaIndex]);
        (*OutDmaChannel)->AddRef();

        *OutServiceGroup = m_ServiceGroup;
        (*OutServiceGroup)->AddRef();
    }

    stream->Release();
    return ntStatus;
}

STDMETHODIMP_(void)
CMiniportWaveCyclicSB16::ServiceWaveISR(IN UCHAR InterruptStatus)
{
    UNREFERENCED_PARAMETER(InterruptStatus);

    if (m_Port && m_ServiceGroup)
    {
        m_Port->Notify(m_ServiceGroup);
    }
}

/*****************************************************************************
 * CMiniportWaveCyclicStreamSB16
 */
CMiniportWaveCyclicStreamSB16::~CMiniportWaveCyclicStreamSB16()
{
    if (m_Miniport)
    {
        if (m_HwRunning)
        {
            StopHardware();
        }
        InterlockedExchange(&m_Miniport->m_DmaBusy[m_DmaIndex], 0);
        PMINIPORTWAVECYCLIC(m_Miniport)->Release();
        m_Miniport = NULL;
    }
}

STDMETHODIMP_(NTSTATUS)
CMiniportWaveCyclicStreamSB16::NonDelegatingQueryInterface
(
    IN  REFIID  Interface,
    OUT PVOID * Object
)
{
    if (IsEqualGUIDAligned(Interface, IID_IUnknown))
    {
        *Object = PVOID(PUNKNOWN(PMINIPORTWAVECYCLICSTREAM(this)));
    }
    else if (IsEqualGUIDAligned(Interface, IID_IMiniportWaveCyclicStream))
    {
        *Object = PVOID(PMINIPORTWAVECYCLICSTREAM(this));
    }
    else
    {
        *Object = NULL;
        return STATUS_INVALID_PARAMETER;
    }

    PUNKNOWN(*Object)->AddRef();
    return STATUS_SUCCESS;
}

NTSTATUS
CMiniportWaveCyclicStreamSB16::Init
(
    IN  CMiniportWaveCyclicSB16 *   Miniport,
    IN  ULONG                       DmaIndex,
    IN  BOOLEAN                     Capture,
    IN  PKSDATAFORMAT               DataFormat
)
{
    m_Miniport = Miniport;
    PMINIPORTWAVECYCLIC(m_Miniport)->AddRef();

    m_DmaIndex   = DmaIndex;
    m_DmaChannel = Miniport->m_DmaChannel[DmaIndex];
    m_Capture    = Capture;
    m_State      = KSSTATE_STOP;
    m_HwRunning  = FALSE;
    m_HwPaused   = FALSE;
    m_LastPosition = 0;
    m_NotificationInterval = 10;
    if (Miniport->m_AdapterCommon->IsPolled())
    {
        m_NotificationInterval = SB16_POLL_MIN_INTERVAL;
    }

    return SetFormat(DataFormat);
}

ULONG
CMiniportWaveCyclicStreamSB16::ComputeFraming(void)
{
    ULONG framing = (m_SampleRate * m_NotificationInterval / 1000) * m_BlockAlign;
    ULONG maxFraming = m_DmaChannel->AllocatedBufferSize() / 2;

    maxFraming -= maxFraming % m_BlockAlign;

    if (framing < m_BlockAlign)
    {
        framing = m_BlockAlign;
    }
    if (framing > maxFraming)
    {
        framing = maxFraming;
    }
    return framing;
}

STDMETHODIMP_(NTSTATUS)
CMiniportWaveCyclicStreamSB16::SetFormat(IN PKSDATAFORMAT Format)
{
    ULONG    rate;
    USHORT   bits, channels;
    NTSTATUS ntStatus;

    if (m_HwRunning)
    {
        return STATUS_INVALID_DEVICE_REQUEST;
    }

    ntStatus = CMiniportWaveCyclicSB16::ValidateFormat(Format, &rate, &bits, &channels);
    if (!NT_SUCCESS(ntStatus))
    {
        return ntStatus;
    }

    // The DMA channel was chosen by sample size when the stream was created.
    ULONG neededIndex = (bits == 16) ? m_Miniport->m_Dma16Index : 0;
    if (neededIndex != m_DmaIndex)
    {
        return STATUS_INVALID_PARAMETER;
    }

    m_SampleRate = rate;
    m_16Bit      = (bits == 16);
    m_Stereo     = (channels == 2);
    m_BlockAlign = channels * bits / 8;

    m_DmaChannel->SetBufferSize(ComputeFraming() * 2);

    return STATUS_SUCCESS;
}

STDMETHODIMP_(ULONG)
CMiniportWaveCyclicStreamSB16::SetNotificationFreq
(
    IN  ULONG   Interval,
    OUT PULONG  FramingSize
)
{
    if (Interval == 0)
    {
        Interval = 10;
    }
    if (m_Miniport->m_AdapterCommon->IsPolled() && Interval < SB16_POLL_MIN_INTERVAL)
    {
        // The poll timer fires every 10-16 ms; a longer period keeps
        // the cyclic buffer from running dry between polls.
        Interval = SB16_POLL_MIN_INTERVAL;
    }
    m_NotificationInterval = Interval;

    ULONG framing = ComputeFraming();
    m_DmaChannel->SetBufferSize(framing * 2);

    *FramingSize = framing;
    return m_NotificationInterval;
}

NTSTATUS
CMiniportWaveCyclicStreamSB16::StartHardware(void)
{
    ULONG bufferSize = m_DmaChannel->BufferSize();
    ULONG align = 2 * m_BlockAlign;

    bufferSize -= bufferSize % align;
    if (bufferSize == 0)
    {
        return STATUS_INVALID_DEVICE_STATE;
    }
    if (bufferSize != m_DmaChannel->BufferSize())
    {
        m_DmaChannel->SetBufferSize(bufferSize);
    }

    // DSP length = samples per half buffer (stereo pairs count as two samples).
    ULONG halfBytes = bufferSize / 2;
    ULONG samples   = m_16Bit ? (halfBytes / 2) : halfBytes;
    ULONG length    = samples - 1;

    if (samples == 0 || samples > 0x10000)
    {
        return STATUS_INVALID_DEVICE_STATE;
    }

    NTSTATUS ntStatus = m_DmaChannel->Start(!m_Capture);
    if (!NT_SUCCESS(ntStatus))
    {
        return ntStatus;
    }

    UCHAR cmd[7];
    cmd[0] = m_Capture ? DSP_CMD_SET_INPUT_RATE : DSP_CMD_SET_OUTPUT_RATE;
    cmd[1] = (UCHAR)(m_SampleRate >> 8);
    cmd[2] = (UCHAR)(m_SampleRate & 0xFF);
    if (m_16Bit)
    {
        cmd[3] = m_Capture ? DSP_CMD_16BIT_IN_AI : DSP_CMD_16BIT_OUT_AI;
        cmd[4] = DSP_MODE_SIGNED;
    }
    else
    {
        cmd[3] = m_Capture ? DSP_CMD_8BIT_IN_AI : DSP_CMD_8BIT_OUT_AI;
        cmd[4] = 0;     // 8-bit PCM is unsigned
    }
    if (m_Stereo)
    {
        cmd[4] |= DSP_MODE_STEREO;
    }
    cmd[5] = (UCHAR)(length & 0xFF);
    cmd[6] = (UCHAR)((length >> 8) & 0xFF);

    ntStatus = m_Miniport->m_AdapterCommon->DspCommand(cmd, sizeof(cmd));
    if (!NT_SUCCESS(ntStatus))
    {
        m_DmaChannel->Stop();
        return ntStatus;
    }

    m_HwRunning = TRUE;
    m_HwPaused  = FALSE;
    return STATUS_SUCCESS;
}

void
CMiniportWaveCyclicStreamSB16::StopHardware(void)
{
    UCHAR cmd[2];
    cmd[0] = m_16Bit ? DSP_CMD_PAUSE_16BIT   : DSP_CMD_PAUSE_8BIT;
    cmd[1] = m_16Bit ? DSP_CMD_EXIT_AI_16BIT : DSP_CMD_EXIT_AI_8BIT;
    m_Miniport->m_AdapterCommon->DspCommand(cmd, sizeof(cmd));

    m_DmaChannel->Stop();

    m_HwRunning = FALSE;
    m_HwPaused  = FALSE;
    m_LastPosition = 0;
}

STDMETHODIMP_(NTSTATUS)
CMiniportWaveCyclicStreamSB16::SetState(IN KSSTATE NewState)
{
    NTSTATUS ntStatus = STATUS_SUCCESS;

    switch (NewState)
    {
        case KSSTATE_STOP:
            if (m_HwRunning)
            {
                StopHardware();
            }
            break;

        case KSSTATE_ACQUIRE:
            break;

        case KSSTATE_PAUSE:
            if (m_HwRunning && !m_HwPaused)
            {
                UCHAR cmd = m_16Bit ? DSP_CMD_PAUSE_16BIT : DSP_CMD_PAUSE_8BIT;
                m_Miniport->m_AdapterCommon->DspCommand(&cmd, 1);
                m_HwPaused = TRUE;
            }
            break;

        case KSSTATE_RUN:
            if (!m_HwRunning)
            {
                ntStatus = StartHardware();
            }
            else if (m_HwPaused)
            {
                UCHAR cmd = m_16Bit ? DSP_CMD_CONTINUE_16BIT : DSP_CMD_CONTINUE_8BIT;
                ntStatus = m_Miniport->m_AdapterCommon->DspCommand(&cmd, 1);
                m_HwPaused = FALSE;
            }
            break;
    }

    if (NT_SUCCESS(ntStatus))
    {
        m_State = NewState;
    }
    return ntStatus;
}

STDMETHODIMP_(NTSTATUS)
CMiniportWaveCyclicStreamSB16::GetPosition(OUT PULONG Position)
{
    if (m_HwRunning)
    {
        ULONG bufferSize = m_DmaChannel->BufferSize();
        ULONG remaining  = m_DmaChannel->ReadCounter();
        ULONG pos = 0;

        if (remaining != 0 && remaining <= bufferSize)
        {
            pos = bufferSize - remaining;
        }
        if (pos >= bufferSize)
        {
            pos = 0;
        }
        m_LastPosition = pos;
    }

    *Position = m_LastPosition;
    return STATUS_SUCCESS;
}

STDMETHODIMP_(NTSTATUS)
CMiniportWaveCyclicStreamSB16::NormalizePhysicalPosition(IN OUT PLONGLONG PhysicalPosition)
{
    *PhysicalPosition = (_100NS_UNITS_PER_SECOND / m_BlockAlign * *PhysicalPosition) / m_SampleRate;
    return STATUS_SUCCESS;
}

STDMETHODIMP_(void)
CMiniportWaveCyclicStreamSB16::Silence(IN PVOID Buffer, IN ULONG ByteCount)
{
    RtlFillMemory(Buffer, ByteCount, m_16Bit ? 0x00 : 0x80);
}
