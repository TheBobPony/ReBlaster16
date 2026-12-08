/*++

Module Name:
    adapter.cpp

Abstract:
    Driver entry, AddDevice and StartDevice for the Sound Blaster 16
    PortCls adapter driver. Splits the card's resources between the
    wave, topology, FM synth (OPL3) and MPU-401 UART subdevices.

--*/

#include <initguid.h>   // instantiate the GUIDs used by this driver
#include "common.h"
#include <dmusicks.h>   // CLSID_PortDMus, CLSID_MiniportDriverDMusUART

#define MAX_MINIPORTS   4

extern "C" DRIVER_INITIALIZE DriverEntry;
DRIVER_ADD_DEVICE AddDevice;

typedef struct _SB16_RESOURCES
{
    LONG    SbPortIndex;
    LONG    MpuPortIndex;
    LONG    FmPortIndex;
    LONG    Dma8Index;
    LONG    Dma16Index;
    ULONG   Dma8Channel;
    ULONG   Dma16Channel;
    ULONG   Irq;
    BOOLEAN HasIrq;
    BOOLEAN Polled;     // set after the adapter starts: timer instead of IRQ
} SB16_RESOURCES, *PSB16_RESOURCES;

/*****************************************************************************
 * ParseResources
 *
 * Identifies the SB16 resources by their sizes:
 *   16 ports  - DSP / mixer base (220h-280h)
 *    2 ports  - MPU-401 (330h / 300h)
 *    4 ports  - OPL3 FM (388h)
 *   DMA 0-3   - 8-bit DMA, DMA 5-7 - 16-bit DMA
 */
static NTSTATUS
ParseResources(IN PRESOURCELIST ResourceList, OUT PSB16_RESOURCES Res)
{
    Res->SbPortIndex  = -1;
    Res->MpuPortIndex = -1;
    Res->FmPortIndex  = -1;
    Res->Dma8Index    = -1;
    Res->Dma16Index   = -1;
    Res->Dma8Channel  = SB16_NO_DMA;
    Res->Dma16Channel = SB16_NO_DMA;
    Res->Irq          = SB16_NO_IRQ;
    Res->HasIrq       = FALSE;
    Res->Polled       = FALSE;

    ULONG nPorts = ResourceList->NumberOfPorts();
    for (ULONG i = 0; i < nPorts; i++)
    {
        PCM_PARTIAL_RESOURCE_DESCRIPTOR desc = ResourceList->FindUntranslatedPort(i);
        if (!desc)
        {
            continue;
        }
        ULONG length = desc->u.Port.Length;

        if (length >= SB16_PORT_RANGE && Res->SbPortIndex < 0)
        {
            Res->SbPortIndex = (LONG)i;
        }
        else if (length >= 4 && length < SB16_PORT_RANGE && Res->FmPortIndex < 0)
        {
            Res->FmPortIndex = (LONG)i;
        }
        else if (length >= 2 && length < 4 && Res->MpuPortIndex < 0)
        {
            Res->MpuPortIndex = (LONG)i;
        }
    }

    if (ResourceList->NumberOfInterrupts() > 0)
    {
        PCM_PARTIAL_RESOURCE_DESCRIPTOR desc = ResourceList->FindUntranslatedInterrupt(0);
        if (desc)
        {
            Res->Irq    = desc->u.Interrupt.Level;
            Res->HasIrq = TRUE;
        }
    }

    ULONG nDmas = ResourceList->NumberOfDmas();
    for (ULONG i = 0; i < nDmas; i++)
    {
        PCM_PARTIAL_RESOURCE_DESCRIPTOR desc = ResourceList->FindUntranslatedDma(i);
        if (!desc)
        {
            continue;
        }
        ULONG channel = desc->u.Dma.Channel;

        if (channel < 4 && Res->Dma8Index < 0)
        {
            Res->Dma8Index   = (LONG)i;
            Res->Dma8Channel = channel;
        }
        else if (channel >= 5 && channel <= 7 && Res->Dma16Index < 0)
        {
            Res->Dma16Index   = (LONG)i;
            Res->Dma16Channel = channel;
        }
    }

    SB16_DBG(("sb16vx: ports sb=%d mpu=%d fm=%d irq=%u dma8=%u dma16=%u\n",
              Res->SbPortIndex, Res->MpuPortIndex, Res->FmPortIndex,
              Res->Irq, Res->Dma8Channel, Res->Dma16Channel));

    // No IRQ is allowed: the driver then polls (see CAdapterCommon::StartPolling).
    if (Res->SbPortIndex < 0 || Res->Dma8Index < 0)
    {
        return STATUS_DEVICE_CONFIGURATION_ERROR;
    }
    return STATUS_SUCCESS;
}

/*****************************************************************************
 * ProbeMpu401
 *
 * Resets the MPU-401 and waits for the 0xFE acknowledge. Emulators such as
 * QEMU have no MPU-401; an empty port reads 0xFF, so the "ready to receive"
 * bit never clears and the probe fails quickly.
 */
#define MPU_STATUS_DRR      0x40    // 0 = ready for a command/data byte
#define MPU_STATUS_DSR      0x80    // 0 = a byte is waiting to be read
#define MPU_CMD_RESET       0xFF
#define MPU_ACK             0xFE

static BOOLEAN
ProbeMpu401(IN PUCHAR Port)
{
    PUCHAR data   = Port;
    PUCHAR status = Port + 1;

    // A real MPU in UART mode takes the first reset without an ACK, so try twice.
    for (ULONG attempt = 0; attempt < 2; attempt++)
    {
        // Drain stale input.
        for (ULONG i = 0; i < 64 && !(READ_PORT_UCHAR(status) & MPU_STATUS_DSR); i++)
        {
            READ_PORT_UCHAR(data);
        }

        ULONG i;
        for (i = 0; i < 10000; i++)
        {
            if (!(READ_PORT_UCHAR(status) & MPU_STATUS_DRR))
            {
                break;
            }
            KeStallExecutionProcessor(1);
        }
        if (i == 10000)
        {
            return FALSE;
        }

        WRITE_PORT_UCHAR(status, MPU_CMD_RESET);

        for (i = 0; i < 10000; i++)
        {
            if (!(READ_PORT_UCHAR(status) & MPU_STATUS_DSR))
            {
                if (READ_PORT_UCHAR(data) == MPU_ACK)
                {
                    return TRUE;
                }
            }
            KeStallExecutionProcessor(1);
        }
    }
    return FALSE;
}

/*****************************************************************************
 * ProbeOpl3
 *
 * Returns TRUE only for a real OPL3. The PortCls FM synth miniport drives the
 * OPL3's second register bank (base+2/base+3), so an OPL2 is not usable. That
 * matters under QEMU, whose "-device adlib" is an OPL2 that maps 388h-38Bh onto
 * one register bank.
 */
static void
OplWrite(IN PUCHAR Port, IN ULONG Bank, IN UCHAR Reg, IN UCHAR Value)
{
    PUCHAR addr = Port + (Bank ? 2 : 0);
    WRITE_PORT_UCHAR(addr, Reg);
    KeStallExecutionProcessor(5);
    WRITE_PORT_UCHAR(addr + 1, Value);
    KeStallExecutionProcessor(30);
}

static BOOLEAN
ProbeOpl3(IN PUCHAR Port)
{
    UCHAR s1, s2, s3;

    // Classic timer test on bank 0: is there an OPL at all?
    OplWrite(Port, 0, 0x04, 0x60);      // mask both timers
    OplWrite(Port, 0, 0x04, 0x80);      // reset IRQ flags
    s1 = READ_PORT_UCHAR(Port);
    OplWrite(Port, 0, 0x02, 0xFF);      // timer 1 count
    OplWrite(Port, 0, 0x04, 0x21);      // start timer 1
    KeStallExecutionProcessor(100);
    s2 = READ_PORT_UCHAR(Port);
    OplWrite(Port, 0, 0x04, 0x60);
    OplWrite(Port, 0, 0x04, 0x80);

    if ((s1 & 0xE0) != 0x00 || (s2 & 0xE0) != 0xC0)
    {
        return FALSE;
    }

    // On an OPL3, bank 1 register 04h is the 4-operator connection select and
    // does not start timers. If the timer fires, bank 1 aliases bank 0 (OPL2).
    OplWrite(Port, 1, 0x04, 0x21);
    KeStallExecutionProcessor(100);
    s3 = READ_PORT_UCHAR(Port);
    OplWrite(Port, 1, 0x04, 0x00);      // OPL3: restore 2-op connections
    OplWrite(Port, 0, 0x04, 0x60);      // OPL2 alias: stop the timer again
    OplWrite(Port, 0, 0x04, 0x80);

    return ((s3 & 0xE0) != 0xC0);
}

/*****************************************************************************
 * ReadFlag
 *
 * Reads a DWORD switch from the driver key; missing means FALSE.
 *   DisableCapture - playback only (set by the INF's QEMU/VirtualBox models)
 *   DisableFm      - leave the OPL3 alone: no probe, no FM synth. Works
 *                    around 86Box's AWE64 emulation (CQM FM engine), which
 *                    corrupts its own heap once the FM chip has been set up.
 */
static BOOLEAN
ReadFlag(IN PDEVICE_OBJECT DeviceObject, IN PCWSTR ValueName)
{
    PREGISTRYKEY key = NULL;
    BOOLEAN      disabled = FALSE;

    NTSTATUS ntStatus = PcNewRegistryKey(&key, NULL, DriverRegistryKey, KEY_READ,
                                         DeviceObject, NULL, NULL, 0, NULL);
    if (NT_SUCCESS(ntStatus))
    {
        UNICODE_STRING name;
        UCHAR buffer[sizeof(KEY_VALUE_PARTIAL_INFORMATION) + sizeof(ULONG)];
        ULONG resultLength = 0;
        PKEY_VALUE_PARTIAL_INFORMATION info = (PKEY_VALUE_PARTIAL_INFORMATION)buffer;

        RtlInitUnicodeString(&name, ValueName);
        ntStatus = key->QueryValueKey(&name, KeyValuePartialInformation,
                                      info, sizeof(buffer), &resultLength);
        if (NT_SUCCESS(ntStatus) && info->Type == REG_DWORD && info->DataLength == sizeof(ULONG))
        {
            disabled = (*(PULONG)info->Data != 0);
        }
        key->Release();
    }
    return disabled;
}

/*****************************************************************************
 * RecordStartResult
 *
 * Leaves the outcome of the last start in the driver key, so a failed start
 * (Code 10) can be diagnosed without a debugger:
 *   reg query HKLM\SYSTEM\CurrentControlSet\Control\Class\{4d36e96c-e325-11ce-bfc1-08002be10318} /s /f SB16 /v
 */
static void
SetDwordValue(IN PREGISTRYKEY Key, IN PCWSTR Name, IN ULONG Value)
{
    UNICODE_STRING name;
    RtlInitUnicodeString(&name, Name);
    Key->SetValueKey(&name, REG_DWORD, &Value, sizeof(Value));
}

static void
RecordStartResult
(
    IN  PDEVICE_OBJECT      DeviceObject,
    IN  PCWSTR              Stage,
    IN  NTSTATUS            Status,
    IN  PSB16_RESOURCES     Res
)
{
    PREGISTRYKEY key = NULL;

    if (!NT_SUCCESS(PcNewRegistryKey(&key, NULL, DriverRegistryKey, KEY_ALL_ACCESS,
                                     DeviceObject, NULL, NULL, 0, NULL)))
    {
        return;
    }

    UNICODE_STRING name;
    RtlInitUnicodeString(&name, L"SB16LastStartStage");
    key->SetValueKey(&name, REG_SZ, (PVOID)Stage, (ULONG)((wcslen(Stage) + 1) * sizeof(WCHAR)));
    SetDwordValue(key, L"SB16LastStartStatus", (ULONG)Status);

    if (Res)
    {
        SetDwordValue(key, L"SB16Irq",   Res->HasIrq ? Res->Irq : 0xFFFFFFFF);
        SetDwordValue(key, L"SB16Dma8",  Res->Dma8Channel);
        SetDwordValue(key, L"SB16Dma16", Res->Dma16Channel);
        SetDwordValue(key, L"SB16Mpu",   Res->MpuPortIndex >= 0);
        SetDwordValue(key, L"SB16Opl3",  Res->FmPortIndex >= 0);
        SetDwordValue(key, L"SB16Polled", Res->Polled);
    }
    key->Release();
}

/*****************************************************************************
 * InstallSubdevice
 */
static NTSTATUS
InstallSubdevice
(
    IN  PDEVICE_OBJECT      DeviceObject,
    IN  PIRP                Irp,
    IN  PWSTR               Name,
    IN  REFGUID             PortClassId,
    IN  REFGUID             MiniportClassId,
    IN  PFNCREATEINSTANCE   MiniportCreate OPTIONAL,
    IN  PUNKNOWN            UnknownAdapter OPTIONAL,
    IN  PRESOURCELIST       ResourceList,
    OUT PUNKNOWN *          OutPortUnknown OPTIONAL
)
{
    NTSTATUS ntStatus;
    PPORT    port = NULL;
    PUNKNOWN miniport = NULL;

    ntStatus = PcNewPort(&port, PortClassId);

    if (NT_SUCCESS(ntStatus))
    {
        if (MiniportCreate)
        {
            ntStatus = MiniportCreate(&miniport, MiniportClassId, NULL, NonPagedPool);
        }
        else
        {
            ntStatus = PcNewMiniport((PMINIPORT *)&miniport, MiniportClassId);
        }
    }

    if (NT_SUCCESS(ntStatus))
    {
        ntStatus = port->Init(DeviceObject, Irp, miniport, UnknownAdapter, ResourceList);
    }

    if (NT_SUCCESS(ntStatus))
    {
        ntStatus = PcRegisterSubdevice(DeviceObject, Name, port);
    }

    if (NT_SUCCESS(ntStatus) && OutPortUnknown)
    {
        ntStatus = port->QueryInterface(IID_IUnknown, (PVOID *)OutPortUnknown);
    }

    if (!NT_SUCCESS(ntStatus))
    {
        SB16_DBG(("sb16vx: InstallSubdevice(%ws) failed 0x%08x\n", Name, ntStatus));
    }

    if (miniport)
    {
        miniport->Release();
    }
    if (port)
    {
        port->Release();
    }
    return ntStatus;
}

/*****************************************************************************
 * NewSublist helper
 */
static NTSTATUS
NewSublist(OUT PRESOURCELIST *Sublist, IN PRESOURCELIST Parent, IN ULONG MaxEntries)
{
    return PcNewResourceSublist(Sublist, NULL, PagedPool, Parent, MaxEntries);
}

/*****************************************************************************
 * StartDevice
 */
static NTSTATUS
StartDevice
(
    IN  PDEVICE_OBJECT  DeviceObject,
    IN  PIRP            Irp,
    IN  PRESOURCELIST   ResourceList
)
{
    NTSTATUS        ntStatus;
    SB16_RESOURCES  res;
    PRESOURCELIST   listAdapter = NULL;
    PRESOURCELIST   listWave    = NULL;
    PRESOURCELIST   listTopo    = NULL;
    PRESOURCELIST   listFm      = NULL;
    PRESOURCELIST   listUart    = NULL;
    PADAPTERCOMMON  adapterCommon = NULL;
    PUNKNOWN        unknownWave = NULL;
    PUNKNOWN        unknownTopo = NULL;
    PUNKNOWN        unknownFm   = NULL;
    PCWSTR          stage = L"resources (no I/O port or 8-bit DMA assigned)";

    ntStatus = ParseResources(ResourceList, &res);
    if (!NT_SUCCESS(ntStatus))
    {
        RecordStartResult(DeviceObject, stage, ntStatus, &res);
        return ntStatus;
    }
    stage = L"sublists";

    //
    // Only install the MIDI subdevices whose hardware is really there
    // (QEMU's sb16 has no MPU-401, and its optional AdLib is an OPL2).
    //
    if (res.MpuPortIndex >= 0)
    {
        PCM_PARTIAL_RESOURCE_DESCRIPTOR desc = ResourceList->FindTranslatedPort(res.MpuPortIndex);
        if (!desc || !ProbeMpu401((PUCHAR)(ULONG_PTR)desc->u.Port.Start.QuadPart))
        {
            SB16_DBG(("sb16vx: no MPU-401 found, MIDI port not installed\n"));
            res.MpuPortIndex = -1;
        }
    }
    if (res.FmPortIndex >= 0 && ReadFlag(DeviceObject, L"DisableFm"))
    {
        SB16_DBG(("sb16vx: FM disabled by registry, OPL3 not touched\n"));
        res.FmPortIndex = -1;
    }
    if (res.FmPortIndex >= 0)
    {
        PCM_PARTIAL_RESOURCE_DESCRIPTOR desc = ResourceList->FindTranslatedPort(res.FmPortIndex);
        if (!desc || !ProbeOpl3((PUCHAR)(ULONG_PTR)desc->u.Port.Start.QuadPart))
        {
            SB16_DBG(("sb16vx: no OPL3 found, FM synth not installed\n"));
            res.FmPortIndex = -1;
        }
    }

    //
    // Build resource sublists.
    //
    ntStatus = NewSublist(&listAdapter, ResourceList, 2);
    if (NT_SUCCESS(ntStatus))
    {
        listAdapter->AddPortFromParent(ResourceList, res.SbPortIndex);
        if (res.HasIrq)
        {
            listAdapter->AddInterruptFromParent(ResourceList, 0);
        }
        ntStatus = NewSublist(&listWave, ResourceList, 4);
    }
    if (NT_SUCCESS(ntStatus))
    {
        listWave->AddPortFromParent(ResourceList, res.SbPortIndex);
        if (res.HasIrq)
        {
            listWave->AddInterruptFromParent(ResourceList, 0);
        }
        listWave->AddDmaFromParent(ResourceList, res.Dma8Index);           // DMA index 0
        if (res.Dma16Index >= 0)
        {
            listWave->AddDmaFromParent(ResourceList, res.Dma16Index);      // DMA index 1
        }
        ntStatus = NewSublist(&listTopo, ResourceList, 1);
    }
    if (NT_SUCCESS(ntStatus))
    {
        listTopo->AddPortFromParent(ResourceList, res.SbPortIndex);

        if (res.FmPortIndex >= 0 && NT_SUCCESS(NewSublist(&listFm, ResourceList, 1)))
        {
            listFm->AddPortFromParent(ResourceList, res.FmPortIndex);
        }
        // The MPU-401 UART miniport needs the interrupt; without one it is skipped.
        if (res.MpuPortIndex >= 0 && res.HasIrq && NT_SUCCESS(NewSublist(&listUart, ResourceList, 2)))
        {
            listUart->AddPortFromParent(ResourceList, res.MpuPortIndex);
            listUart->AddInterruptFromParent(ResourceList, 0);
        }
    }

    //
    // Adapter common object: DSP reset/detection, mixer, shared interrupt.
    //
    if (NT_SUCCESS(ntStatus))
    {
        PUNKNOWN unknownCommon = NULL;

        stage = L"adapter (DSP reset/version, mixer)";
        ntStatus = NewAdapterCommon(&unknownCommon, IID_IAdapterCommon, NULL, NonPagedPool);
        if (NT_SUCCESS(ntStatus))
        {
            ntStatus = unknownCommon->QueryInterface(IID_IAdapterCommon, (PVOID *)&adapterCommon);
            unknownCommon->Release();
        }
        if (NT_SUCCESS(ntStatus))
        {
            ntStatus = adapterCommon->Init(listAdapter,
                                           DeviceObject,
                                           res.Irq,
                                           res.Dma8Channel,
                                           res.Dma16Channel);
        }
        if (NT_SUCCESS(ntStatus))
        {
            res.Polled = adapterCommon->IsPolled();
            stage = L"power management registration";
            ntStatus = PcRegisterAdapterPowerManagement(PUNKNOWN(adapterCommon), DeviceObject);
        }
        if (NT_SUCCESS(ntStatus) && ReadFlag(DeviceObject, L"DisableCapture"))
        {
            SB16_DBG(("sb16vx: capture disabled by registry (playback only)\n"));
            adapterCommon->SetCaptureDisabled(TRUE);
        }
    }

    //
    // Topology and wave filters.
    //
    if (NT_SUCCESS(ntStatus))
    {
        stage = L"topology subdevice";
        ntStatus = InstallSubdevice(DeviceObject, Irp, L"Topology",
                                    CLSID_PortTopology, CLSID_PortTopology,
                                    CreateMiniportTopologySB16,
                                    PUNKNOWN(adapterCommon), listTopo, &unknownTopo);
    }
    if (NT_SUCCESS(ntStatus))
    {
        stage = L"wave subdevice (ISA DMA adapter or buffer)";
        ntStatus = InstallSubdevice(DeviceObject, Irp, L"Wave",
                                    CLSID_PortWaveCyclic, CLSID_PortWaveCyclic,
                                    CreateMiniportWaveCyclicSB16,
                                    PUNKNOWN(adapterCommon), listWave, &unknownWave);
    }

    //
    // Optional MIDI devices built into PortCls. Failure is not fatal.
    //
    if (NT_SUCCESS(ntStatus) && listFm)
    {
        InstallSubdevice(DeviceObject, Irp, L"FMSynth",
                         CLSID_PortMidi, CLSID_MiniportDriverFmSynth,
                         NULL, PUNKNOWN(adapterCommon), listFm, &unknownFm);
    }
    if (NT_SUCCESS(ntStatus) && listUart && adapterCommon->GetInterruptSync())
    {
        // The MPU-401 shares the SB16 IRQ; hand the UART miniport the
        // adapter's interrupt sync object so both ISRs hang off one interrupt.
        InstallSubdevice(DeviceObject, Irp, L"Uart",
                         CLSID_PortDMus, CLSID_MiniportDriverDMusUART,
                         NULL, PUNKNOWN(adapterCommon->GetInterruptSync()), listUart, NULL);
    }

    //
    // Physical connections between the filters.
    //
    if (NT_SUCCESS(ntStatus))
    {
        PcRegisterPhysicalConnection(DeviceObject,
                                     unknownWave, WAVE_PIN_RENDER_SOURCE,
                                     unknownTopo, TOPO_PIN_WAVEOUT_SOURCE);
        if (!adapterCommon->IsCaptureDisabled())
        {
            PcRegisterPhysicalConnection(DeviceObject,
                                         unknownTopo, TOPO_PIN_WAVEIN_DEST,
                                         unknownWave, WAVE_PIN_CAPTURE_SINK);
        }
        if (unknownFm)
        {
            PcRegisterPhysicalConnection(DeviceObject,
                                         unknownFm, FMSYNTH_PIN_BRIDGE_OUT,
                                         unknownTopo, TOPO_PIN_SYNTH_SOURCE);
        }
    }

    RecordStartResult(DeviceObject, NT_SUCCESS(ntStatus) ? L"started" : stage, ntStatus, &res);

    if (unknownFm)     unknownFm->Release();
    if (unknownWave)   unknownWave->Release();
    if (unknownTopo)   unknownTopo->Release();
    if (adapterCommon) adapterCommon->Release();
    if (listUart)      listUart->Release();
    if (listFm)        listFm->Release();
    if (listTopo)      listTopo->Release();
    if (listWave)      listWave->Release();
    if (listAdapter)   listAdapter->Release();

    return ntStatus;
}

/*****************************************************************************
 * AddDevice
 */
NTSTATUS
AddDevice
(
    IN  PDRIVER_OBJECT  DriverObject,
    IN  PDEVICE_OBJECT  PhysicalDeviceObject
)
{
    return PcAddAdapterDevice(DriverObject,
                              PhysicalDeviceObject,
                              PCPFNSTARTDEVICE(StartDevice),
                              MAX_MINIPORTS,
                              0);
}

/*****************************************************************************
 * DriverEntry
 */
extern "C" NTSTATUS
DriverEntry
(
    IN  PDRIVER_OBJECT  DriverObject,
    IN  PUNICODE_STRING RegistryPathName
)
{
    return PcInitializeAdapterDriver(DriverObject,
                                     RegistryPathName,
                                     (PDRIVER_ADD_DEVICE)AddDevice);
}
