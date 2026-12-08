/*++

Module Name:
    mintopo.cpp

Abstract:
    Topology miniport for the Sound Blaster 16 CT1745 mixer.

      Wave out --> [Wave vol] --------------------+
      Synth ----> [Synth vol] ---------+---------->|
      CD -------> [CD vol] -> [CD mute] ---------->|SUM -> [Master vol] -> [Master mute] -> Line out
      Line in --> [Line vol] -> [Line mute] ------>|
      Mic ------> [Mic vol] -> [Mic mute] -------->|
                       \  \  \   \
                        +--+--+---+--> [Recording source MUX] -> [Input gain] -> Wave in

--*/

#include "common.h"

#define DB(x)   ((LONG)(x) * 65536L)

enum
{
    NODE_WAVEOUT_VOLUME = 0,
    NODE_SYNTH_VOLUME,
    NODE_CD_VOLUME,
    NODE_LINEIN_VOLUME,
    NODE_MIC_VOLUME,
    NODE_CD_MUTE,
    NODE_LINEIN_MUTE,
    NODE_MIC_MUTE,
    NODE_MAIN_SUM,
    NODE_MASTER_VOLUME,
    NODE_MASTER_MUTE,
    NODE_WAVEIN_MUX,
    NODE_WAVEIN_VOLUME,
    NODE_COUNT
};

// MUX input pin numbers == KSPROPERTY_AUDIO_MUX_SOURCE values.
enum
{
    MUX_SOURCE_MIC = 1,
    MUX_SOURCE_CD,
    MUX_SOURCE_LINEIN,
    MUX_SOURCE_SYNTH,
    MUX_SOURCE_MAX = MUX_SOURCE_SYNTH
};

typedef struct _LEVEL_INFO
{
    ULONG   Node;
    UCHAR   RegLeft;
    UCHAR   RegRight;       // same as RegLeft for mono controls
    UCHAR   Shift;          // bit position of the field in the register
    UCHAR   Bits;           // width of the field
    LONG    Minimum;        // 1/65536 dB
    LONG    Maximum;
    LONG    Step;
    LONG    Default;
} LEVEL_INFO, *PLEVEL_INFO;

static const LEVEL_INFO LevelInfo[] =
{
    { NODE_WAVEOUT_VOLUME, MIX_VOICE_L,      MIX_VOICE_R,      3, 5, DB(-62), DB(0),  DB(2), DB(-6)  },
    { NODE_SYNTH_VOLUME,   MIX_MIDI_L,       MIX_MIDI_R,       3, 5, DB(-62), DB(0),  DB(2), DB(-6)  },
    { NODE_CD_VOLUME,      MIX_CD_L,         MIX_CD_R,         3, 5, DB(-62), DB(0),  DB(2), DB(-6)  },
    { NODE_LINEIN_VOLUME,  MIX_LINE_L,       MIX_LINE_R,       3, 5, DB(-62), DB(0),  DB(2), DB(-6)  },
    { NODE_MIC_VOLUME,     MIX_MIC,          MIX_MIC,          3, 5, DB(-62), DB(0),  DB(2), DB(-14) },
    { NODE_MASTER_VOLUME,  MIX_MASTER_L,     MIX_MASTER_R,     3, 5, DB(-62), DB(0),  DB(2), DB(0)   },
    { NODE_WAVEIN_VOLUME,  MIX_INPUT_GAIN_L, MIX_INPUT_GAIN_R, 6, 2, DB(0),   DB(18), DB(6), DB(0)   },
};

static const LEVEL_INFO *
FindLevelInfo(ULONG Node)
{
    for (ULONG i = 0; i < SIZEOF_ARRAY(LevelInfo); i++)
    {
        if (LevelInfo[i].Node == Node)
        {
            return &LevelInfo[i];
        }
    }
    return NULL;
}

static BOOLEAN
IsMono(const LEVEL_INFO *Info)
{
    return (Info->RegLeft == Info->RegRight);
}

/*****************************************************************************
 * Miniport class
 */
class CMiniportTopologySB16 :
    public IMiniportTopology,
    public CUnknown
{
private:
    PADAPTERCOMMON  m_AdapterCommon;
    PPORTTOPOLOGY   m_Port;
    FAST_MUTEX      m_Lock;
    LONG            m_Level[NODE_COUNT][2];
    BOOLEAN         m_Mute[NODE_COUNT];
    ULONG           m_MuxSource;

    UCHAR LevelToRegister(const LEVEL_INFO *Info, LONG Level);
    void  ApplyLevel(const LEVEL_INFO *Info);
    void  ApplyOutputSwitches(void);
    void  ApplyMux(void);

public:
    DECLARE_STD_UNKNOWN();
    DEFINE_STD_CONSTRUCTOR(CMiniportTopologySB16);
    ~CMiniportTopologySB16();

    IMP_IMiniportTopology;

    friend NTSTATUS PropertyHandler_Level(IN PPCPROPERTY_REQUEST PropertyRequest);
    friend NTSTATUS PropertyHandler_Mute(IN PPCPROPERTY_REQUEST PropertyRequest);
    friend NTSTATUS PropertyHandler_Mux(IN PPCPROPERTY_REQUEST PropertyRequest);
};

NTSTATUS PropertyHandler_Level(IN PPCPROPERTY_REQUEST PropertyRequest);
NTSTATUS PropertyHandler_Mute(IN PPCPROPERTY_REQUEST PropertyRequest);
NTSTATUS PropertyHandler_Mux(IN PPCPROPERTY_REQUEST PropertyRequest);
NTSTATUS PropertyHandler_CpuResources(IN PPCPROPERTY_REQUEST PropertyRequest);

/*****************************************************************************
 * Automation tables
 */
static PCPROPERTY_ITEM PropertiesVolume[] =
{
    {
        &KSPROPSETID_Audio,
        KSPROPERTY_AUDIO_VOLUMELEVEL,
        PCPROPERTY_ITEM_FLAG_GET | PCPROPERTY_ITEM_FLAG_SET | PCPROPERTY_ITEM_FLAG_BASICSUPPORT,
        PropertyHandler_Level
    },
    {
        &KSPROPSETID_Audio,
        KSPROPERTY_AUDIO_CPU_RESOURCES,
        PCPROPERTY_ITEM_FLAG_GET | PCPROPERTY_ITEM_FLAG_BASICSUPPORT,
        PropertyHandler_CpuResources
    }
};
DEFINE_PCAUTOMATION_TABLE_PROP(AutomationVolume, PropertiesVolume);

static PCPROPERTY_ITEM PropertiesMute[] =
{
    {
        &KSPROPSETID_Audio,
        KSPROPERTY_AUDIO_MUTE,
        PCPROPERTY_ITEM_FLAG_GET | PCPROPERTY_ITEM_FLAG_SET | PCPROPERTY_ITEM_FLAG_BASICSUPPORT,
        PropertyHandler_Mute
    },
    {
        &KSPROPSETID_Audio,
        KSPROPERTY_AUDIO_CPU_RESOURCES,
        PCPROPERTY_ITEM_FLAG_GET | PCPROPERTY_ITEM_FLAG_BASICSUPPORT,
        PropertyHandler_CpuResources
    }
};
DEFINE_PCAUTOMATION_TABLE_PROP(AutomationMute, PropertiesMute);

static PCPROPERTY_ITEM PropertiesMux[] =
{
    {
        &KSPROPSETID_Audio,
        KSPROPERTY_AUDIO_MUX_SOURCE,
        PCPROPERTY_ITEM_FLAG_GET | PCPROPERTY_ITEM_FLAG_SET | PCPROPERTY_ITEM_FLAG_BASICSUPPORT,
        PropertyHandler_Mux
    },
    {
        &KSPROPSETID_Audio,
        KSPROPERTY_AUDIO_CPU_RESOURCES,
        PCPROPERTY_ITEM_FLAG_GET | PCPROPERTY_ITEM_FLAG_BASICSUPPORT,
        PropertyHandler_CpuResources
    }
};
DEFINE_PCAUTOMATION_TABLE_PROP(AutomationMux, PropertiesMux);

/*****************************************************************************
 * Filter description
 */
static KSDATARANGE TopoDataRangesBridge[] =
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

static PKSDATARANGE TopoDataRangePointersBridge[] =
{
    &TopoDataRangesBridge[0]
};

#define TOPO_BRIDGE_PIN(flow, category)                         \
    {                                                           \
        0, 0, 0,                                                \
        NULL,                                                   \
        {                                                       \
            0, NULL,                                            \
            0, NULL,                                            \
            SIZEOF_ARRAY(TopoDataRangePointersBridge),          \
            TopoDataRangePointersBridge,                        \
            flow,                                               \
            KSPIN_COMMUNICATION_NONE,                           \
            category,                                           \
            NULL,                                               \
            0                                                   \
        }                                                       \
    }

static PCPIN_DESCRIPTOR TopoPins[TOPO_PIN_COUNT] =
{
    TOPO_BRIDGE_PIN(KSPIN_DATAFLOW_IN,  &KSCATEGORY_AUDIO),             // TOPO_PIN_WAVEOUT_SOURCE
    TOPO_BRIDGE_PIN(KSPIN_DATAFLOW_IN,  &KSNODETYPE_SYNTHESIZER),       // TOPO_PIN_SYNTH_SOURCE
    TOPO_BRIDGE_PIN(KSPIN_DATAFLOW_IN,  &KSNODETYPE_CD_PLAYER),         // TOPO_PIN_CD_SOURCE
    TOPO_BRIDGE_PIN(KSPIN_DATAFLOW_IN,  &KSNODETYPE_LINE_CONNECTOR),    // TOPO_PIN_LINEIN_SOURCE
    TOPO_BRIDGE_PIN(KSPIN_DATAFLOW_IN,  &KSNODETYPE_MICROPHONE),        // TOPO_PIN_MIC_SOURCE
    TOPO_BRIDGE_PIN(KSPIN_DATAFLOW_OUT, &KSNODETYPE_SPEAKER),           // TOPO_PIN_LINEOUT_DEST
    TOPO_BRIDGE_PIN(KSPIN_DATAFLOW_OUT, &KSCATEGORY_AUDIO),             // TOPO_PIN_WAVEIN_DEST
};

static PCNODE_DESCRIPTOR TopoNodes[NODE_COUNT] =
{
    { 0, &AutomationVolume, &KSNODETYPE_VOLUME, &KSAUDFNAME_WAVE_VOLUME      },  // NODE_WAVEOUT_VOLUME
    { 0, &AutomationVolume, &KSNODETYPE_VOLUME, &KSAUDFNAME_MIDI_VOLUME      },  // NODE_SYNTH_VOLUME
    { 0, &AutomationVolume, &KSNODETYPE_VOLUME, &KSAUDFNAME_CD_VOLUME        },  // NODE_CD_VOLUME
    { 0, &AutomationVolume, &KSNODETYPE_VOLUME, &KSAUDFNAME_LINE_IN_VOLUME   },  // NODE_LINEIN_VOLUME
    { 0, &AutomationVolume, &KSNODETYPE_VOLUME, &KSAUDFNAME_MIC_VOLUME       },  // NODE_MIC_VOLUME
    { 0, &AutomationMute,   &KSNODETYPE_MUTE,   &KSAUDFNAME_CD_MUTE          },  // NODE_CD_MUTE
    { 0, &AutomationMute,   &KSNODETYPE_MUTE,   &KSAUDFNAME_LINE_MUTE        },  // NODE_LINEIN_MUTE
    { 0, &AutomationMute,   &KSNODETYPE_MUTE,   &KSAUDFNAME_MIC_MUTE         },  // NODE_MIC_MUTE
    { 0, NULL,              &KSNODETYPE_SUM,    NULL                         },  // NODE_MAIN_SUM
    { 0, &AutomationVolume, &KSNODETYPE_VOLUME, &KSAUDFNAME_MASTER_VOLUME    },  // NODE_MASTER_VOLUME
    { 0, &AutomationMute,   &KSNODETYPE_MUTE,   &KSAUDFNAME_MASTER_MUTE      },  // NODE_MASTER_MUTE
    { 0, &AutomationMux,    &KSNODETYPE_MUX,    &KSAUDFNAME_RECORDING_SOURCE },  // NODE_WAVEIN_MUX
    { 0, &AutomationVolume, &KSNODETYPE_VOLUME, &KSAUDFNAME_WAVE_IN_VOLUME   },  // NODE_WAVEIN_VOLUME
};

static PCCONNECTION_DESCRIPTOR TopoConnections[] =
{
    // Playback paths into the main mix
    { PCFILTER_NODE,        TOPO_PIN_WAVEOUT_SOURCE, NODE_WAVEOUT_VOLUME, 1 },
    { NODE_WAVEOUT_VOLUME,  0,                       NODE_MAIN_SUM,       1 },

    { PCFILTER_NODE,        TOPO_PIN_SYNTH_SOURCE,   NODE_SYNTH_VOLUME,   1 },
    { NODE_SYNTH_VOLUME,    0,                       NODE_MAIN_SUM,       1 },

    { PCFILTER_NODE,        TOPO_PIN_CD_SOURCE,      NODE_CD_VOLUME,      1 },
    { NODE_CD_VOLUME,       0,                       NODE_CD_MUTE,        1 },
    { NODE_CD_MUTE,         0,                       NODE_MAIN_SUM,       1 },

    { PCFILTER_NODE,        TOPO_PIN_LINEIN_SOURCE,  NODE_LINEIN_VOLUME,  1 },
    { NODE_LINEIN_VOLUME,   0,                       NODE_LINEIN_MUTE,    1 },
    { NODE_LINEIN_MUTE,     0,                       NODE_MAIN_SUM,       1 },

    { PCFILTER_NODE,        TOPO_PIN_MIC_SOURCE,     NODE_MIC_VOLUME,     1 },
    { NODE_MIC_VOLUME,      0,                       NODE_MIC_MUTE,       1 },
    { NODE_MIC_MUTE,        0,                       NODE_MAIN_SUM,       1 },

    // Main mix to line out
    { NODE_MAIN_SUM,        0,                       NODE_MASTER_VOLUME,  1 },
    { NODE_MASTER_VOLUME,   0,                       NODE_MASTER_MUTE,    1 },
    { NODE_MASTER_MUTE,     0,                       PCFILTER_NODE,       TOPO_PIN_LINEOUT_DEST },

    // Recording source selection
    { NODE_MIC_VOLUME,      0,                       NODE_WAVEIN_MUX,     MUX_SOURCE_MIC },
    { NODE_CD_VOLUME,       0,                       NODE_WAVEIN_MUX,     MUX_SOURCE_CD },
    { NODE_LINEIN_VOLUME,   0,                       NODE_WAVEIN_MUX,     MUX_SOURCE_LINEIN },
    { NODE_SYNTH_VOLUME,    0,                       NODE_WAVEIN_MUX,     MUX_SOURCE_SYNTH },
    { NODE_WAVEIN_MUX,      0,                       NODE_WAVEIN_VOLUME,  1 },
    { NODE_WAVEIN_VOLUME,   0,                       PCFILTER_NODE,       TOPO_PIN_WAVEIN_DEST },
};

static GUID TopoCategories[] =
{
    STATICGUIDOF(KSCATEGORY_AUDIO),
    STATICGUIDOF(KSCATEGORY_TOPOLOGY)
};

static PCFILTER_DESCRIPTOR TopoFilterDescriptor =
{
    0,
    NULL,
    sizeof(PCPIN_DESCRIPTOR),
    SIZEOF_ARRAY(TopoPins),
    TopoPins,
    sizeof(PCNODE_DESCRIPTOR),
    SIZEOF_ARRAY(TopoNodes),
    TopoNodes,
    SIZEOF_ARRAY(TopoConnections),
    TopoConnections,
    SIZEOF_ARRAY(TopoCategories),
    TopoCategories
};

/*****************************************************************************
 * CreateMiniportTopologySB16
 */
NTSTATUS
CreateMiniportTopologySB16
(
    OUT PUNKNOWN *  Unknown,
    IN  REFCLSID,
    IN  PUNKNOWN    UnknownOuter OPTIONAL,
    IN  POOL_TYPE   PoolType
)
{
    STD_CREATE_BODY_WITH_TAG_(CMiniportTopologySB16, Unknown, UnknownOuter, PoolType, SB16_POOLTAG, PMINIPORTTOPOLOGY);
}

CMiniportTopologySB16::~CMiniportTopologySB16()
{
    if (m_AdapterCommon)
    {
        m_AdapterCommon->Release();
        m_AdapterCommon = NULL;
    }
    if (m_Port)
    {
        m_Port->Release();
        m_Port = NULL;
    }
}

STDMETHODIMP_(NTSTATUS)
CMiniportTopologySB16::NonDelegatingQueryInterface
(
    IN  REFIID  Interface,
    OUT PVOID * Object
)
{
    if (IsEqualGUIDAligned(Interface, IID_IUnknown))
    {
        *Object = PVOID(PUNKNOWN(PMINIPORTTOPOLOGY(this)));
    }
    else if (IsEqualGUIDAligned(Interface, IID_IMiniport))
    {
        *Object = PVOID(PMINIPORT(this));
    }
    else if (IsEqualGUIDAligned(Interface, IID_IMiniportTopology))
    {
        *Object = PVOID(PMINIPORTTOPOLOGY(this));
    }
    else
    {
        *Object = NULL;
        return STATUS_INVALID_PARAMETER;
    }

    PUNKNOWN(*Object)->AddRef();
    return STATUS_SUCCESS;
}

STDMETHODIMP_(NTSTATUS)
CMiniportTopologySB16::GetDescription(OUT PPCFILTER_DESCRIPTOR *OutFilterDescriptor)
{
    *OutFilterDescriptor = &TopoFilterDescriptor;
    return STATUS_SUCCESS;
}

STDMETHODIMP_(NTSTATUS)
CMiniportTopologySB16::DataRangeIntersection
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
    return STATUS_NOT_IMPLEMENTED;
}

STDMETHODIMP_(NTSTATUS)
CMiniportTopologySB16::Init
(
    IN  PUNKNOWN        UnknownAdapter,
    IN  PRESOURCELIST   ResourceList,
    IN  PPORTTOPOLOGY   Port
)
{
    UNREFERENCED_PARAMETER(ResourceList);

    NTSTATUS ntStatus = UnknownAdapter->QueryInterface(IID_IAdapterCommon, (PVOID *)&m_AdapterCommon);
    if (!NT_SUCCESS(ntStatus))
    {
        return ntStatus;
    }

    m_Port = Port;
    m_Port->AddRef();

    ExInitializeFastMutex(&m_Lock);

    // Defaults: everything audible except the microphone loopback (feedback).
    RtlZeroMemory(m_Mute, sizeof(m_Mute));
    m_Mute[NODE_MIC_MUTE] = TRUE;
    ApplyOutputSwitches();

    for (ULONG i = 0; i < SIZEOF_ARRAY(LevelInfo); i++)
    {
        m_Level[LevelInfo[i].Node][0] = LevelInfo[i].Default;
        m_Level[LevelInfo[i].Node][1] = LevelInfo[i].Default;
        ApplyLevel(&LevelInfo[i]);
    }

    m_MuxSource = MUX_SOURCE_MIC;
    ApplyMux();

    m_AdapterCommon->MixerWrite(MIX_OUTPUT_GAIN_L, 0);
    m_AdapterCommon->MixerWrite(MIX_OUTPUT_GAIN_R, 0);
    m_AdapterCommon->MixerWrite(MIX_TREBLE_L, 0x80);
    m_AdapterCommon->MixerWrite(MIX_TREBLE_R, 0x80);
    m_AdapterCommon->MixerWrite(MIX_BASS_L, 0x80);
    m_AdapterCommon->MixerWrite(MIX_BASS_R, 0x80);

    return STATUS_SUCCESS;
}

/*****************************************************************************
 * Hardware helpers
 */
UCHAR
CMiniportTopologySB16::LevelToRegister(const LEVEL_INFO *Info, LONG Level)
{
    LONG maxSteps = (1L << Info->Bits) - 1;
    LONG steps = (Level - Info->Minimum + Info->Step / 2) / Info->Step;

    if (steps < 0)
    {
        steps = 0;
    }
    if (steps > maxSteps)
    {
        steps = maxSteps;
    }
    return (UCHAR)(steps << Info->Shift);
}

void
CMiniportTopologySB16::ApplyLevel(const LEVEL_INFO *Info)
{
    UCHAR left, right;

    if (Info->Node == NODE_MASTER_VOLUME && m_Mute[NODE_MASTER_MUTE])
    {
        // The CT1745 has no master mute bit; use the lowest attenuation step.
        left = right = 0;
    }
    else
    {
        left  = LevelToRegister(Info, m_Level[Info->Node][0]);
        right = LevelToRegister(Info, m_Level[Info->Node][1]);
    }

    m_AdapterCommon->MixerWrite(Info->RegLeft, left);
    if (!IsMono(Info))
    {
        m_AdapterCommon->MixerWrite(Info->RegRight, right);
    }
}

void
CMiniportTopologySB16::ApplyOutputSwitches(void)
{
    UCHAR value = 0;

    if (!m_Mute[NODE_CD_MUTE])
    {
        value |= OUTSW_CD_L | OUTSW_CD_R;
    }
    if (!m_Mute[NODE_LINEIN_MUTE])
    {
        value |= OUTSW_LINE_L | OUTSW_LINE_R;
    }
    if (!m_Mute[NODE_MIC_MUTE])
    {
        value |= OUTSW_MIC;
    }
    m_AdapterCommon->MixerWrite(MIX_OUTPUT_SWITCHES, value);
}

void
CMiniportTopologySB16::ApplyMux(void)
{
    UCHAR left = 0, right = 0;

    switch (m_MuxSource)
    {
        case MUX_SOURCE_MIC:    left = INSW_MIC;    right = INSW_MIC;    break;
        case MUX_SOURCE_CD:     left = INSW_CD_L;   right = INSW_CD_R;   break;
        case MUX_SOURCE_LINEIN: left = INSW_LINE_L; right = INSW_LINE_R; break;
        case MUX_SOURCE_SYNTH:  left = INSW_MIDI_L; right = INSW_MIDI_R; break;
    }
    m_AdapterCommon->MixerWrite(MIX_INPUT_L_SWITCHES, left);
    m_AdapterCommon->MixerWrite(MIX_INPUT_R_SWITCHES, right);
}

/*****************************************************************************
 * Property handlers
 */
static NTSTATUS
ValidateValueSize(IN PPCPROPERTY_REQUEST PropertyRequest, IN ULONG Needed)
{
    if (PropertyRequest->ValueSize == 0)
    {
        PropertyRequest->ValueSize = Needed;
        return STATUS_BUFFER_OVERFLOW;
    }
    if (PropertyRequest->ValueSize < Needed)
    {
        return STATUS_BUFFER_TOO_SMALL;
    }
    return STATUS_SUCCESS;
}

static NTSTATUS
BasicSupportAccessFlags(IN PPCPROPERTY_REQUEST PropertyRequest, IN ULONG AccessFlags, IN ULONG VarType)
{
    if (PropertyRequest->ValueSize >= sizeof(KSPROPERTY_DESCRIPTION))
    {
        PKSPROPERTY_DESCRIPTION desc = PKSPROPERTY_DESCRIPTION(PropertyRequest->Value);
        desc->AccessFlags       = AccessFlags;
        desc->DescriptionSize   = sizeof(KSPROPERTY_DESCRIPTION);
        desc->PropTypeSet.Set   = KSPROPTYPESETID_General;
        desc->PropTypeSet.Id    = VarType;
        desc->PropTypeSet.Flags = 0;
        desc->MembersListCount  = 0;
        desc->Reserved          = 0;
        PropertyRequest->ValueSize = sizeof(KSPROPERTY_DESCRIPTION);
        return STATUS_SUCCESS;
    }
    if (PropertyRequest->ValueSize >= sizeof(ULONG))
    {
        *PULONG(PropertyRequest->Value) = AccessFlags;
        PropertyRequest->ValueSize = sizeof(ULONG);
        return STATUS_SUCCESS;
    }
    PropertyRequest->ValueSize = sizeof(KSPROPERTY_DESCRIPTION);
    return STATUS_BUFFER_OVERFLOW;
}

NTSTATUS
PropertyHandler_Level(IN PPCPROPERTY_REQUEST PropertyRequest)
{
    CMiniportTopologySB16 *that = (CMiniportTopologySB16 *)(PMINIPORTTOPOLOGY)PropertyRequest->MajorTarget;
    const LEVEL_INFO *info = FindLevelInfo(PropertyRequest->Node);

    if (!info || PropertyRequest->PropertyItem->Id != KSPROPERTY_AUDIO_VOLUMELEVEL)
    {
        return STATUS_INVALID_DEVICE_REQUEST;
    }

    ULONG channels = IsMono(info) ? 1 : 2;

    if (PropertyRequest->Verb & KSPROPERTY_TYPE_BASICSUPPORT)
    {
        ULONG fullSize = sizeof(KSPROPERTY_DESCRIPTION) +
                         sizeof(KSPROPERTY_MEMBERSHEADER) +
                         sizeof(KSPROPERTY_STEPPING_LONG) * channels;

        if (PropertyRequest->ValueSize >= sizeof(KSPROPERTY_DESCRIPTION))
        {
            PKSPROPERTY_DESCRIPTION desc = PKSPROPERTY_DESCRIPTION(PropertyRequest->Value);
            desc->AccessFlags       = KSPROPERTY_TYPE_BASICSUPPORT | KSPROPERTY_TYPE_GET | KSPROPERTY_TYPE_SET;
            desc->DescriptionSize   = fullSize;
            desc->PropTypeSet.Set   = KSPROPTYPESETID_General;
            desc->PropTypeSet.Id    = VT_I4;
            desc->PropTypeSet.Flags = 0;
            desc->MembersListCount  = 1;
            desc->Reserved          = 0;

            if (PropertyRequest->ValueSize >= fullSize)
            {
                PKSPROPERTY_MEMBERSHEADER members = PKSPROPERTY_MEMBERSHEADER(desc + 1);
                members->MembersFlags = KSPROPERTY_MEMBER_STEPPEDRANGES;
                members->MembersSize  = sizeof(KSPROPERTY_STEPPING_LONG);
                members->MembersCount = channels;
                members->Flags        = KSPROPERTY_MEMBER_FLAG_BASICSUPPORT_MULTICHANNEL;

                PKSPROPERTY_STEPPING_LONG range = PKSPROPERTY_STEPPING_LONG(members + 1);
                for (ULONG i = 0; i < channels; i++)
                {
                    range[i].Bounds.SignedMinimum = info->Minimum;
                    range[i].Bounds.SignedMaximum = info->Maximum;
                    range[i].SteppingDelta        = info->Step;
                    range[i].Reserved             = 0;
                }
                PropertyRequest->ValueSize = fullSize;
            }
            else
            {
                PropertyRequest->ValueSize = sizeof(KSPROPERTY_DESCRIPTION);
            }
            return STATUS_SUCCESS;
        }
        if (PropertyRequest->ValueSize >= sizeof(ULONG))
        {
            *PULONG(PropertyRequest->Value) = KSPROPERTY_TYPE_BASICSUPPORT | KSPROPERTY_TYPE_GET | KSPROPERTY_TYPE_SET;
            PropertyRequest->ValueSize = sizeof(ULONG);
            return STATUS_SUCCESS;
        }
        PropertyRequest->ValueSize = fullSize;
        return STATUS_BUFFER_OVERFLOW;
    }

    if (PropertyRequest->InstanceSize < sizeof(LONG))
    {
        return STATUS_INVALID_PARAMETER;
    }
    LONG channel = *PLONG(PropertyRequest->Instance);
    if (channel != -1 && (channel < 0 || (ULONG)channel >= channels))
    {
        return STATUS_INVALID_PARAMETER;
    }

    NTSTATUS ntStatus = ValidateValueSize(PropertyRequest, sizeof(LONG));
    if (!NT_SUCCESS(ntStatus) || ntStatus == STATUS_BUFFER_OVERFLOW)
    {
        return ntStatus;
    }

    ExAcquireFastMutex(&that->m_Lock);

    if (PropertyRequest->Verb & KSPROPERTY_TYPE_GET)
    {
        *PLONG(PropertyRequest->Value) = that->m_Level[info->Node][(channel == -1) ? 0 : channel];
        PropertyRequest->ValueSize = sizeof(LONG);
    }
    else if (PropertyRequest->Verb & KSPROPERTY_TYPE_SET)
    {
        LONG level = *PLONG(PropertyRequest->Value);
        if (level < info->Minimum)
        {
            level = info->Minimum;
        }
        if (level > info->Maximum)
        {
            level = info->Maximum;
        }
        // Quantize so a get returns what the hardware really does.
        level = info->Minimum + ((level - info->Minimum + info->Step / 2) / info->Step) * info->Step;

        if (channel == -1 || IsMono(info))
        {
            that->m_Level[info->Node][0] = level;
            that->m_Level[info->Node][1] = level;
        }
        else
        {
            that->m_Level[info->Node][channel] = level;
        }
        that->ApplyLevel(info);
    }
    else
    {
        ntStatus = STATUS_INVALID_DEVICE_REQUEST;
    }

    ExReleaseFastMutex(&that->m_Lock);
    return ntStatus;
}

NTSTATUS
PropertyHandler_Mute(IN PPCPROPERTY_REQUEST PropertyRequest)
{
    CMiniportTopologySB16 *that = (CMiniportTopologySB16 *)(PMINIPORTTOPOLOGY)PropertyRequest->MajorTarget;
    ULONG node = PropertyRequest->Node;

    if (node != NODE_CD_MUTE && node != NODE_LINEIN_MUTE &&
        node != NODE_MIC_MUTE && node != NODE_MASTER_MUTE)
    {
        return STATUS_INVALID_DEVICE_REQUEST;
    }

    if (PropertyRequest->Verb & KSPROPERTY_TYPE_BASICSUPPORT)
    {
        return BasicSupportAccessFlags(PropertyRequest,
                                       KSPROPERTY_TYPE_BASICSUPPORT | KSPROPERTY_TYPE_GET | KSPROPERTY_TYPE_SET,
                                       VT_BOOL);
    }

    NTSTATUS ntStatus = ValidateValueSize(PropertyRequest, sizeof(BOOL));
    if (!NT_SUCCESS(ntStatus) || ntStatus == STATUS_BUFFER_OVERFLOW)
    {
        return ntStatus;
    }

    ExAcquireFastMutex(&that->m_Lock);

    if (PropertyRequest->Verb & KSPROPERTY_TYPE_GET)
    {
        *PBOOL(PropertyRequest->Value) = that->m_Mute[node];
        PropertyRequest->ValueSize = sizeof(BOOL);
    }
    else if (PropertyRequest->Verb & KSPROPERTY_TYPE_SET)
    {
        that->m_Mute[node] = (*PBOOL(PropertyRequest->Value)) ? TRUE : FALSE;
        if (node == NODE_MASTER_MUTE)
        {
            that->ApplyLevel(FindLevelInfo(NODE_MASTER_VOLUME));
        }
        else
        {
            that->ApplyOutputSwitches();
        }
    }
    else
    {
        ntStatus = STATUS_INVALID_DEVICE_REQUEST;
    }

    ExReleaseFastMutex(&that->m_Lock);
    return ntStatus;
}

NTSTATUS
PropertyHandler_Mux(IN PPCPROPERTY_REQUEST PropertyRequest)
{
    CMiniportTopologySB16 *that = (CMiniportTopologySB16 *)(PMINIPORTTOPOLOGY)PropertyRequest->MajorTarget;

    if (PropertyRequest->Node != NODE_WAVEIN_MUX)
    {
        return STATUS_INVALID_DEVICE_REQUEST;
    }

    if (PropertyRequest->Verb & KSPROPERTY_TYPE_BASICSUPPORT)
    {
        return BasicSupportAccessFlags(PropertyRequest,
                                       KSPROPERTY_TYPE_BASICSUPPORT | KSPROPERTY_TYPE_GET | KSPROPERTY_TYPE_SET,
                                       VT_UI4);
    }

    NTSTATUS ntStatus = ValidateValueSize(PropertyRequest, sizeof(ULONG));
    if (!NT_SUCCESS(ntStatus) || ntStatus == STATUS_BUFFER_OVERFLOW)
    {
        return ntStatus;
    }

    ExAcquireFastMutex(&that->m_Lock);

    if (PropertyRequest->Verb & KSPROPERTY_TYPE_GET)
    {
        *PULONG(PropertyRequest->Value) = that->m_MuxSource;
        PropertyRequest->ValueSize = sizeof(ULONG);
    }
    else if (PropertyRequest->Verb & KSPROPERTY_TYPE_SET)
    {
        ULONG source = *PULONG(PropertyRequest->Value);
        if (source < MUX_SOURCE_MIC || source > MUX_SOURCE_MAX)
        {
            ntStatus = STATUS_INVALID_PARAMETER;
        }
        else
        {
            that->m_MuxSource = source;
            that->ApplyMux();
        }
    }
    else
    {
        ntStatus = STATUS_INVALID_DEVICE_REQUEST;
    }

    ExReleaseFastMutex(&that->m_Lock);
    return ntStatus;
}

NTSTATUS
PropertyHandler_CpuResources(IN PPCPROPERTY_REQUEST PropertyRequest)
{
    if (PropertyRequest->Verb & KSPROPERTY_TYPE_BASICSUPPORT)
    {
        return BasicSupportAccessFlags(PropertyRequest,
                                       KSPROPERTY_TYPE_BASICSUPPORT | KSPROPERTY_TYPE_GET,
                                       VT_I4);
    }

    NTSTATUS ntStatus = ValidateValueSize(PropertyRequest, sizeof(LONG));
    if (!NT_SUCCESS(ntStatus) || ntStatus == STATUS_BUFFER_OVERFLOW)
    {
        return ntStatus;
    }

    if (PropertyRequest->Verb & KSPROPERTY_TYPE_GET)
    {
        *PLONG(PropertyRequest->Value) = KSAUDIO_CPU_RESOURCES_NOT_HOST_CPU;
        PropertyRequest->ValueSize = sizeof(LONG);
        return STATUS_SUCCESS;
    }
    return STATUS_INVALID_DEVICE_REQUEST;
}
