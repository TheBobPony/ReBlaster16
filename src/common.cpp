/*++

Module Name:
    common.cpp

Abstract:
    CAdapterCommon: DSP/mixer access, interrupt handling and power management
    shared by the wave and topology miniports.

--*/

#include "common.h"

#define DSP_IO_TIMEOUT_US       20000   // 20 ms worst case per byte
#define DSP_RESET_TIMEOUT_US    100000  // 100 ms for reset ack

/*****************************************************************************
 * CAdapterCommon
 */
class CAdapterCommon :
    public IAdapterCommon,
    public IAdapterPowerManagement,
    public CUnknown
{
private:
    PUCHAR              m_Base;
    PDEVICE_OBJECT      m_DeviceObject;
    PINTERRUPTSYNC      m_InterruptSync;
    BOOLEAN             m_InterruptConnected;
    PWAVEMINIPORTSB16   m_WaveMiniport;     // weak reference
    KSPIN_LOCK          m_DspLock;
    USHORT              m_DspVersion;
    UCHAR               m_IrqSelect;
    UCHAR               m_DmaSelect;
    DEVICE_POWER_STATE  m_PowerState;
    BOOLEAN             m_CaptureDisabled;
    UCHAR               m_MixerShadow[256];

    // Polled mode: no interrupt connected, a periodic timer stands in for it.
    BOOLEAN             m_Polled;
    BOOLEAN             m_PollTimerSet;
    KSPIN_LOCK          m_PollLock;         // mixer index register + m_WaveMiniport
    KTIMER              m_PollTimer;
    KDPC                m_PollDpc;

    BOOLEAN WriteDspRaw(UCHAR Value);
    BOOLEAN ReadDspRaw(PUCHAR Value);
    BOOLEAN ResetDsp(void);
    void    ProgramResources(void);
    void    MixerWriteDirect(UCHAR Reg, UCHAR Value);
    UCHAR   AckDmaInterrupts(void);
    void    StartPolling(void);

    static KDEFERRED_ROUTINE PollDpcRoutine;
    static NTSTATUS InterruptServiceRoutine(PINTERRUPTSYNC InterruptSync, PVOID DynamicContext);
    static NTSTATUS SyncMixerWrite(PINTERRUPTSYNC InterruptSync, PVOID DynamicContext);
    static NTSTATUS SyncSetWaveMiniport(PINTERRUPTSYNC InterruptSync, PVOID DynamicContext);

public:
    DECLARE_STD_UNKNOWN();
    DEFINE_STD_CONSTRUCTOR(CAdapterCommon);
    ~CAdapterCommon();

    // IAdapterCommon
    STDMETHODIMP_(NTSTATUS) Init
    (
        IN  PRESOURCELIST   ResourceList,
        IN  PDEVICE_OBJECT  DeviceObject,
        IN  ULONG           Irq,
        IN  ULONG           Dma8,
        IN  ULONG           Dma16
    );
    STDMETHODIMP_(PINTERRUPTSYNC) GetInterruptSync(void);
    STDMETHODIMP_(void) SetWaveMiniport(IN PWAVEMINIPORTSB16 Miniport);
    STDMETHODIMP_(NTSTATUS) DspCommand(IN const UCHAR *Bytes, IN ULONG Count);
    STDMETHODIMP_(void) MixerWrite(IN UCHAR Reg, IN UCHAR Value);
    STDMETHODIMP_(UCHAR) MixerRead(IN UCHAR Reg);
    STDMETHODIMP_(USHORT) GetDspVersion(void);
    STDMETHODIMP_(PDEVICE_OBJECT) GetDeviceObject(void) { return m_DeviceObject; }
    STDMETHODIMP_(void) SetCaptureDisabled(IN BOOLEAN Disabled) { m_CaptureDisabled = Disabled; }
    STDMETHODIMP_(BOOLEAN) IsCaptureDisabled(void) { return m_CaptureDisabled; }
    STDMETHODIMP_(BOOLEAN) IsPolled(void) { return m_Polled; }

    // IAdapterPowerManagement
    IMP_IAdapterPowerManagement;
};

typedef struct _MIXER_WRITE_CONTEXT
{
    CAdapterCommon *    This;
    UCHAR               Reg;
    UCHAR               Value;
} MIXER_WRITE_CONTEXT, *PMIXER_WRITE_CONTEXT;

typedef struct _SET_WAVE_CONTEXT
{
    PWAVEMINIPORTSB16 * Target;
    PWAVEMINIPORTSB16   Value;
} SET_WAVE_CONTEXT, *PSET_WAVE_CONTEXT;

/*****************************************************************************
 * NewAdapterCommon
 */
NTSTATUS
NewAdapterCommon
(
    OUT PUNKNOWN *  Unknown,
    IN  REFCLSID,
    IN  PUNKNOWN    UnknownOuter OPTIONAL,
    IN  POOL_TYPE   PoolType
)
{
    STD_CREATE_BODY_(CAdapterCommon, Unknown, UnknownOuter, PoolType, PADAPTERCOMMON);
}

CAdapterCommon::~CAdapterCommon()
{
    if (m_PollTimerSet)
    {
        KeCancelTimer(&m_PollTimer);
        KeFlushQueuedDpcs();
        m_PollTimerSet = FALSE;
    }
    if (m_InterruptSync)
    {
        if (m_InterruptConnected)
        {
            m_InterruptSync->Disconnect();
            m_InterruptConnected = FALSE;
        }
        m_InterruptSync->Release();
        m_InterruptSync = NULL;
    }
}

STDMETHODIMP_(NTSTATUS)
CAdapterCommon::NonDelegatingQueryInterface
(
    IN  REFIID  Interface,
    OUT PVOID * Object
)
{
    if (IsEqualGUIDAligned(Interface, IID_IUnknown))
    {
        *Object = PVOID(PUNKNOWN(PADAPTERCOMMON(this)));
    }
    else if (IsEqualGUIDAligned(Interface, IID_IAdapterCommon))
    {
        *Object = PVOID(PADAPTERCOMMON(this));
    }
    else if (IsEqualGUIDAligned(Interface, IID_IAdapterPowerManagement))
    {
        *Object = PVOID(PADAPTERPOWERMANAGEMENT(this));
    }
    else
    {
        *Object = NULL;
        return STATUS_INVALID_PARAMETER;
    }

    PUNKNOWN(*Object)->AddRef();
    return STATUS_SUCCESS;
}

/*****************************************************************************
 * Low level DSP I/O. Callers serialize access.
 */
BOOLEAN
CAdapterCommon::WriteDspRaw(UCHAR Value)
{
    for (ULONG i = 0; i < DSP_IO_TIMEOUT_US; i++)
    {
        if (!(READ_PORT_UCHAR(m_Base + DSP_REG_WRITE) & 0x80))
        {
            WRITE_PORT_UCHAR(m_Base + DSP_REG_WRITE, Value);
            return TRUE;
        }
        KeStallExecutionProcessor(1);
    }
    SB16_DBG(("sb16vx: DSP write timeout (0x%02x)\n", Value));
    return FALSE;
}

BOOLEAN
CAdapterCommon::ReadDspRaw(PUCHAR Value)
{
    for (ULONG i = 0; i < DSP_IO_TIMEOUT_US; i++)
    {
        if (READ_PORT_UCHAR(m_Base + DSP_REG_DATA_AVAIL) & 0x80)
        {
            *Value = READ_PORT_UCHAR(m_Base + DSP_REG_READ);
            return TRUE;
        }
        KeStallExecutionProcessor(1);
    }
    return FALSE;
}

BOOLEAN
CAdapterCommon::ResetDsp(void)
{
    WRITE_PORT_UCHAR(m_Base + DSP_REG_RESET, 1);
    KeStallExecutionProcessor(10);
    WRITE_PORT_UCHAR(m_Base + DSP_REG_RESET, 0);

    for (ULONG i = 0; i < DSP_RESET_TIMEOUT_US / 10; i++)
    {
        if (READ_PORT_UCHAR(m_Base + DSP_REG_DATA_AVAIL) & 0x80)
        {
            if (READ_PORT_UCHAR(m_Base + DSP_REG_READ) == DSP_RESET_ACK)
            {
                return TRUE;
            }
        }
        KeStallExecutionProcessor(10);
    }
    return FALSE;
}

void
CAdapterCommon::MixerWriteDirect(UCHAR Reg, UCHAR Value)
{
    WRITE_PORT_UCHAR(m_Base + DSP_REG_MIXER_ADDR, Reg);
    KeStallExecutionProcessor(1);
    WRITE_PORT_UCHAR(m_Base + DSP_REG_MIXER_DATA, Value);
    KeStallExecutionProcessor(1);
}

void
CAdapterCommon::ProgramResources(void)
{
    // On jumper-less non-PnP SB16 cards these select IRQ and DMA. On PnP cards
    // they mirror the PnP configuration, so writing the same values is harmless.
    if (m_IrqSelect)
    {
        MixerWriteDirect(MIX_IRQ_SELECT, m_IrqSelect);
    }
    if (m_DmaSelect)
    {
        MixerWriteDirect(MIX_DMA_SELECT, m_DmaSelect);
    }
    if (m_Polled)
    {
        // Nothing services the IRQ line in polled mode. An ISA PnP SB16
        // configured with no IRQ still drives a line: 86Box's raises IRQ 0,
        // the system timer, on every block, which brings Windows down. A
        // non-PnP card would hold whatever line it is jumpered to, possibly
        // one a PCI device uses. Mask the card's interrupts; the poll timer
        // still sees the pending bits in register 82h.
        MixerWriteDirect(MIX_IRQ_MASK, 0x00);
    }
}

/*****************************************************************************
 * CAdapterCommon::Init
 */
STDMETHODIMP_(NTSTATUS)
CAdapterCommon::Init
(
    IN  PRESOURCELIST   ResourceList,
    IN  PDEVICE_OBJECT  DeviceObject,
    IN  ULONG           Irq,
    IN  ULONG           Dma8,
    IN  ULONG           Dma16
)
{
    NTSTATUS ntStatus;

    m_DeviceObject = DeviceObject;
    m_PowerState   = PowerDeviceD0;
    KeInitializeSpinLock(&m_DspLock);
    KeInitializeSpinLock(&m_PollLock);

    PCM_PARTIAL_RESOURCE_DESCRIPTOR port = ResourceList->FindTranslatedPort(0);
    if (!port)
    {
        return STATUS_DEVICE_CONFIGURATION_ERROR;
    }
    m_Base = (PUCHAR)(ULONG_PTR)port->u.Port.Start.QuadPart;

    if (!ResetDsp())
    {
        SB16_DBG(("sb16vx: no DSP found at %p\n", m_Base));
        return STATUS_DEVICE_NOT_CONNECTED;
    }

    UCHAR major = 0, minor = 0;
    if (!WriteDspRaw(DSP_CMD_GET_VERSION) || !ReadDspRaw(&major) || !ReadDspRaw(&minor))
    {
        return STATUS_DEVICE_NOT_CONNECTED;
    }
    m_DspVersion = (USHORT)((major << 8) | minor);
    SB16_DBG(("sb16vx: DSP version %u.%02u at %p\n", major, minor, m_Base));

    if (major < 4)
    {
        // Pre-SB16 DSPs (SB, SB Pro) lack 16-bit DMA and the CT1745 mixer.
        return STATUS_NOT_SUPPORTED;
    }

    switch (Irq)
    {
        case 2: case 9: m_IrqSelect = 0x01; break;
        case 5:         m_IrqSelect = 0x02; break;
        case 7:         m_IrqSelect = 0x04; break;
        case 10:        m_IrqSelect = 0x08; break;
        default:        m_IrqSelect = 0;    break;
    }

    m_DmaSelect = 0;
    switch (Dma8)
    {
        case 0: m_DmaSelect |= 0x01; break;
        case 1: m_DmaSelect |= 0x02; break;
        case 3: m_DmaSelect |= 0x08; break;
    }
    switch (Dma16)
    {
        case 5: m_DmaSelect |= 0x20; break;
        case 6: m_DmaSelect |= 0x40; break;
        case 7: m_DmaSelect |= 0x80; break;
    }

    // Reset the mixer to power-on defaults, then select IRQ/DMA.
    MixerWriteDirect(MIX_RESET, 0);
    KeStallExecutionProcessor(100);
    ProgramResources();

    for (ULONG reg = MIX_FIRST_SAVED; reg <= MIX_LAST_SAVED; reg++)
    {
        WRITE_PORT_UCHAR(m_Base + DSP_REG_MIXER_ADDR, (UCHAR)reg);
        KeStallExecutionProcessor(1);
        m_MixerShadow[reg] = READ_PORT_UCHAR(m_Base + DSP_REG_MIXER_DATA);
    }

    WriteDspRaw(DSP_CMD_SPEAKER_ON);

    // Clear any stale interrupt.
    READ_PORT_UCHAR(m_Base + DSP_REG_DATA_AVAIL);
    READ_PORT_UCHAR(m_Base + DSP_REG_ACK16);

    if (Irq == SB16_NO_IRQ)
    {
        // Windows assigned no IRQ (ACPI systems that hold every ISA IRQ, or
        // the "no IRQ" INF model). Auto-init DMA keeps running whether or not
        // its interrupt is acknowledged, so a timer can drive the wave port.
        SB16_DBG(("sb16vx: no IRQ assigned, using polled mode\n"));
        StartPolling();
        return STATUS_SUCCESS;
    }

    ntStatus = PcNewInterruptSync(&m_InterruptSync, NULL, ResourceList, 0, InterruptSyncModeRepeat);
    if (NT_SUCCESS(ntStatus))
    {
        ntStatus = m_InterruptSync->RegisterServiceRoutine(InterruptServiceRoutine, PVOID(this), FALSE);
    }
    if (NT_SUCCESS(ntStatus))
    {
        ntStatus = m_InterruptSync->Connect();
    }
    if (NT_SUCCESS(ntStatus))
    {
        m_InterruptConnected = TRUE;
    }
    else
    {
        // Not fatal: fall back to polling.
        SB16_DBG(("sb16vx: interrupt setup failed 0x%08x, using polled mode\n", ntStatus));
        if (m_InterruptSync)
        {
            m_InterruptSync->Release();
            m_InterruptSync = NULL;
        }
        StartPolling();
    }

    return STATUS_SUCCESS;
}

void
CAdapterCommon::StartPolling(void)
{
    LARGE_INTEGER due;

    m_Polled = TRUE;
    MixerWriteDirect(MIX_IRQ_MASK, 0x00);   // see ProgramResources
    READ_PORT_UCHAR(m_Base + DSP_REG_DATA_AVAIL);
    READ_PORT_UCHAR(m_Base + DSP_REG_ACK16);

    KeInitializeDpc(&m_PollDpc, PollDpcRoutine, PVOID(this));
    KeInitializeTimerEx(&m_PollTimer, NotificationTimer);

    due.QuadPart = -(LONGLONG)SB16_POLL_PERIOD_MS * 10000;
    KeSetTimerEx(&m_PollTimer, due, SB16_POLL_PERIOD_MS, &m_PollDpc);
    m_PollTimerSet = TRUE;
}

/*****************************************************************************
 * AckDmaInterrupts
 *
 * Reads the mixer interrupt status and acknowledges pending DSP DMA
 * interrupts. Caller holds the interrupt sync (ISR) or m_PollLock (polled).
 */
UCHAR
CAdapterCommon::AckDmaInterrupts(void)
{
    WRITE_PORT_UCHAR(m_Base + DSP_REG_MIXER_ADDR, MIX_IRQ_STATUS);
    UCHAR status = READ_PORT_UCHAR(m_Base + DSP_REG_MIXER_DATA);
    UCHAR handled = 0;

    if (status & IRQSTAT_8BIT)
    {
        READ_PORT_UCHAR(m_Base + DSP_REG_DATA_AVAIL);
        handled |= IRQSTAT_8BIT;
    }
    if (status & IRQSTAT_16BIT)
    {
        READ_PORT_UCHAR(m_Base + DSP_REG_ACK16);
        handled |= IRQSTAT_16BIT;
    }
    return handled;
}

/*****************************************************************************
 * PollDpcRoutine
 *
 * Polled mode: runs every SB16_POLL_PERIOD_MS. Clears the DSP's pending
 * interrupt flags (harmless if nothing is pending) and lets the wave port
 * copy data up to the current DMA position.
 */
VOID
CAdapterCommon::PollDpcRoutine
(
    IN  PKDPC   Dpc,
    IN  PVOID   DeferredContext,
    IN  PVOID   SystemArgument1,
    IN  PVOID   SystemArgument2
)
{
    UNREFERENCED_PARAMETER(Dpc);
    UNREFERENCED_PARAMETER(SystemArgument1);
    UNREFERENCED_PARAMETER(SystemArgument2);

    CAdapterCommon *that = (CAdapterCommon *)DeferredContext;
    UCHAR handled = 0;

    KeAcquireSpinLockAtDpcLevel(&that->m_PollLock);
    if (that->m_PowerState == PowerDeviceD0)
    {
        handled = that->AckDmaInterrupts();
    }
    if (that->m_WaveMiniport)
    {
        that->m_WaveMiniport->ServiceWaveISR(handled);
    }
    KeReleaseSpinLockFromDpcLevel(&that->m_PollLock);
}

STDMETHODIMP_(PINTERRUPTSYNC)
CAdapterCommon::GetInterruptSync(void)
{
    return m_InterruptSync;
}

STDMETHODIMP_(USHORT)
CAdapterCommon::GetDspVersion(void)
{
    return m_DspVersion;
}

/*****************************************************************************
 * Interrupt handling
 */
NTSTATUS
CAdapterCommon::InterruptServiceRoutine
(
    IN  PINTERRUPTSYNC  InterruptSync,
    IN  PVOID           DynamicContext
)
{
    UNREFERENCED_PARAMETER(InterruptSync);

    CAdapterCommon *that = (CAdapterCommon *)DynamicContext;
    UCHAR handled = that->AckDmaInterrupts();

    if (!handled)
    {
        // Not ours (or an MPU-401 interrupt for the UART miniport).
        return STATUS_UNSUCCESSFUL;
    }

    if (that->m_WaveMiniport)
    {
        that->m_WaveMiniport->ServiceWaveISR(handled);
    }
    return STATUS_SUCCESS;
}

NTSTATUS
CAdapterCommon::SyncSetWaveMiniport(PINTERRUPTSYNC InterruptSync, PVOID DynamicContext)
{
    UNREFERENCED_PARAMETER(InterruptSync);
    PSET_WAVE_CONTEXT ctx = (PSET_WAVE_CONTEXT)DynamicContext;
    *ctx->Target = ctx->Value;
    return STATUS_SUCCESS;
}

STDMETHODIMP_(void)
CAdapterCommon::SetWaveMiniport(IN PWAVEMINIPORTSB16 Miniport)
{
    if (m_InterruptSync && m_InterruptConnected)
    {
        SET_WAVE_CONTEXT ctx = { &m_WaveMiniport, Miniport };
        m_InterruptSync->CallSynchronizedRoutine(SyncSetWaveMiniport, &ctx);
    }
    else
    {
        KIRQL oldIrql;
        KeAcquireSpinLock(&m_PollLock, &oldIrql);
        m_WaveMiniport = Miniport;
        KeReleaseSpinLock(&m_PollLock, oldIrql);
    }
}

/*****************************************************************************
 * DSP commands (serialized between render and capture streams).
 */
STDMETHODIMP_(NTSTATUS)
CAdapterCommon::DspCommand(IN const UCHAR *Bytes, IN ULONG Count)
{
    NTSTATUS ntStatus = STATUS_SUCCESS;
    KIRQL oldIrql;

    KeAcquireSpinLock(&m_DspLock, &oldIrql);
    for (ULONG i = 0; i < Count; i++)
    {
        if (!WriteDspRaw(Bytes[i]))
        {
            ntStatus = STATUS_IO_TIMEOUT;
            break;
        }
    }
    KeReleaseSpinLock(&m_DspLock, oldIrql);

    return ntStatus;
}

/*****************************************************************************
 * Mixer access. The ISR uses the mixer index register too, so writes go
 * through the interrupt sync object.
 */
NTSTATUS
CAdapterCommon::SyncMixerWrite(PINTERRUPTSYNC InterruptSync, PVOID DynamicContext)
{
    UNREFERENCED_PARAMETER(InterruptSync);
    PMIXER_WRITE_CONTEXT ctx = (PMIXER_WRITE_CONTEXT)DynamicContext;
    ctx->This->MixerWriteDirect(ctx->Reg, ctx->Value);
    return STATUS_SUCCESS;
}

STDMETHODIMP_(void)
CAdapterCommon::MixerWrite(IN UCHAR Reg, IN UCHAR Value)
{
    m_MixerShadow[Reg] = Value;

    if (m_PowerState != PowerDeviceD0)
    {
        // Applied when the device returns to D0.
        return;
    }

    if (m_InterruptSync && m_InterruptConnected)
    {
        MIXER_WRITE_CONTEXT ctx = { this, Reg, Value };
        m_InterruptSync->CallSynchronizedRoutine(SyncMixerWrite, &ctx);
    }
    else
    {
        KIRQL oldIrql;
        KeAcquireSpinLock(&m_PollLock, &oldIrql);
        MixerWriteDirect(Reg, Value);
        KeReleaseSpinLock(&m_PollLock, oldIrql);
    }
}

STDMETHODIMP_(UCHAR)
CAdapterCommon::MixerRead(IN UCHAR Reg)
{
    return m_MixerShadow[Reg];
}

/*****************************************************************************
 * IAdapterPowerManagement
 */
STDMETHODIMP_(void)
CAdapterCommon::PowerChangeState(IN POWER_STATE NewState)
{
    if (NewState.DeviceState == m_PowerState)
    {
        return;
    }

    if (NewState.DeviceState == PowerDeviceD0)
    {
        if (ResetDsp())
        {
            if (m_InterruptSync && m_InterruptConnected)
            {
                for (ULONG reg = MIX_FIRST_SAVED; reg <= MIX_LAST_SAVED; reg++)
                {
                    MIXER_WRITE_CONTEXT ctx = { this, (UCHAR)reg, m_MixerShadow[reg] };
                    m_InterruptSync->CallSynchronizedRoutine(SyncMixerWrite, &ctx);
                }
            }
            else
            {
                KIRQL oldIrql;
                KeAcquireSpinLock(&m_PollLock, &oldIrql);
                for (ULONG reg = MIX_FIRST_SAVED; reg <= MIX_LAST_SAVED; reg++)
                {
                    MixerWriteDirect((UCHAR)reg, m_MixerShadow[reg]);
                }
                ProgramResources();
                KeReleaseSpinLock(&m_PollLock, oldIrql);
            }
            if (m_InterruptConnected)
            {
                ProgramResources();
            }
            WriteDspRaw(DSP_CMD_SPEAKER_ON);
        }
    }

    m_PowerState = NewState.DeviceState;
}

STDMETHODIMP_(NTSTATUS)
CAdapterCommon::QueryPowerChangeState(IN POWER_STATE NewStateQuery)
{
    UNREFERENCED_PARAMETER(NewStateQuery);
    return STATUS_SUCCESS;
}

STDMETHODIMP_(NTSTATUS)
CAdapterCommon::QueryDeviceCapabilities(IN PDEVICE_CAPABILITIES PowerDeviceCaps)
{
    UNREFERENCED_PARAMETER(PowerDeviceCaps);
    return STATUS_SUCCESS;
}
