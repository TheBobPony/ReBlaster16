/*++

Module Name:
    dmachan.cpp

Abstract:
    ISA system DMA channel object (see dmachan.h).

--*/

#include "dmachan.h"

#define ISA_DMA_BOUNDARY    0x10000     // 8237 page boundary (64 KB, also safe for 16-bit channels)

// Exported by ntoskrnl since Windows XP; declared in ntifs.h, which cannot be
// mixed with the wdm.h that PortCls uses.
extern "C" NTKERNELAPI PDEVICE_OBJECT IoGetDeviceAttachmentBaseRef(IN PDEVICE_OBJECT DeviceObject);

// Declared in ntddk.h, which PortCls drivers do not include.
extern "C" NTKERNELAPI PHYSICAL_ADDRESS MmGetPhysicalAddress(IN PVOID BaseAddress);

/*****************************************************************************
 * 8237 DMA controller registers (ISA system DMA).
 *   Controller 1: channels 0-3, byte transfers, 64 KB pages.
 *   Controller 2: channels 4-7, word transfers, 128 KB pages; the address and
 *   count registers hold word values.
 */
static const USHORT s_AddrPort[8]  = { 0x00, 0x02, 0x04, 0x06, 0xC0, 0xC4, 0xC8, 0xCC };
static const USHORT s_CountPort[8] = { 0x01, 0x03, 0x05, 0x07, 0xC2, 0xC6, 0xCA, 0xCE };
static const USHORT s_PagePort[8]  = { 0x87, 0x83, 0x81, 0x82, 0x8F, 0x8B, 0x89, 0x8A };

#define DMA1_MASK       0x0A
#define DMA1_MODE       0x0B
#define DMA1_FLIPFLOP   0x0C
#define DMA2_MASK       0xD4
#define DMA2_MODE       0xD6
#define DMA2_FLIPFLOP   0xD8

#define DMA_MODE_SINGLE     0x40
#define DMA_MODE_AUTOINIT   0x10
#define DMA_MODE_READ_MEM   0x08    // memory -> device (playback)
#define DMA_MODE_WRITE_MEM  0x04    // device -> memory (capture)
#define DMA_MASK_SET        0x04

#define ISA_DMA_HIGHEST     0x00FFFFFF  // 24-bit ISA address space

// The mode, mask and flip-flop registers are shared by all channels of a
// controller, so every multi-register sequence is done under one lock.
// A zeroed KSPIN_LOCK is an initialized, released lock.
static KSPIN_LOCK s_8237Lock;

static __inline void
OutB(IN USHORT Port, IN UCHAR Value)
{
    WRITE_PORT_UCHAR((PUCHAR)(ULONG_PTR)Port, Value);
}

static __inline UCHAR
InB(IN USHORT Port)
{
    return READ_PORT_UCHAR((PUCHAR)(ULONG_PTR)Port);
}

void
CDmaChannelSB16::Mask8237(void)
{
    KIRQL oldIrql;
    KeAcquireSpinLock(&s_8237Lock, &oldIrql);
    OutB((m_Channel >= 4) ? DMA2_MASK : DMA1_MASK, (UCHAR)(DMA_MASK_SET | (m_Channel & 3)));
    KeReleaseSpinLock(&s_8237Lock, oldIrql);
}

void
CDmaChannelSB16::Program8237(IN BOOLEAN WriteToDevice)
{
    BOOLEAN wide   = (m_Channel >= 4);
    ULONG   pa     = m_BufferPa.LowPart;
    ULONG   units  = wide ? (m_BufferSize / 2) : m_BufferSize;
    ULONG   addr   = wide ? ((pa >> 1) & 0xFFFF) : (pa & 0xFFFF);
    UCHAR   mode   = (UCHAR)(DMA_MODE_SINGLE | DMA_MODE_AUTOINIT |
                             (WriteToDevice ? DMA_MODE_READ_MEM : DMA_MODE_WRITE_MEM) |
                             (m_Channel & 3));
    USHORT  maskPort = wide ? DMA2_MASK : DMA1_MASK;
    USHORT  modePort = wide ? DMA2_MODE : DMA1_MODE;
    USHORT  ffPort   = wide ? DMA2_FLIPFLOP : DMA1_FLIPFLOP;
    KIRQL   oldIrql;

    KeAcquireSpinLock(&s_8237Lock, &oldIrql);
    OutB(maskPort, (UCHAR)(DMA_MASK_SET | (m_Channel & 3)));
    OutB(ffPort, 0);
    OutB(modePort, mode);
    OutB(s_AddrPort[m_Channel], (UCHAR)(addr & 0xFF));
    OutB(s_AddrPort[m_Channel], (UCHAR)(addr >> 8));
    // Page register: A16-A23 (bit 0 is ignored by 16-bit channels).
    OutB(s_PagePort[m_Channel], (UCHAR)((pa >> 16) & 0xFF));
    OutB(ffPort, 0);
    OutB(s_CountPort[m_Channel], (UCHAR)((units - 1) & 0xFF));
    OutB(s_CountPort[m_Channel], (UCHAR)((units - 1) >> 8));
    OutB(maskPort, (UCHAR)(m_Channel & 3));      // unmask
    KeReleaseSpinLock(&s_8237Lock, oldIrql);
}

ULONG
CDmaChannelSB16::ReadCount8237(void)
{
    USHORT ffPort = (m_Channel >= 4) ? DMA2_FLIPFLOP : DMA1_FLIPFLOP;
    USHORT port   = s_CountPort[m_Channel];
    ULONG  a, b;
    KIRQL  oldIrql;

    // The counter can change between the two byte reads; read until two
    // consecutive values agree closely.
    KeAcquireSpinLock(&s_8237Lock, &oldIrql);
    OutB(ffPort, 0);
    a = InB(port); a |= (ULONG)InB(port) << 8;
    b = a;
    for (ULONG i = 0; i < 8; i++)
    {
        OutB(ffPort, 0);
        b = InB(port); b |= (ULONG)InB(port) << 8;
        if (a >= b && a - b < 0x10)
        {
            break;
        }
        a = b;
    }
    KeReleaseSpinLock(&s_8237Lock, oldIrql);

    // Count register = transfers left - 1 (0xFFFF right at terminal count).
    ULONG left  = (b + 1) & 0xFFFF;
    ULONG bytes = (m_Channel >= 4) ? left * 2 : left;
    if (bytes == 0 || bytes > m_BufferSize)
    {
        bytes = m_BufferSize;
    }
    return bytes;
}

CDmaChannelSB16::~CDmaChannelSB16()
{
    if (m_Active)
    {
        Stop();
    }
    FreeBuffer();
    if (m_DmaAdapter)
    {
        m_DmaAdapter->DmaOperations->PutDmaAdapter(m_DmaAdapter);
        m_DmaAdapter = NULL;
    }
}

STDMETHODIMP_(NTSTATUS)
CDmaChannelSB16::NonDelegatingQueryInterface
(
    IN  REFIID  Interface,
    OUT PVOID * Object
)
{
    if (IsEqualGUIDAligned(Interface, IID_IUnknown))
    {
        *Object = PVOID(PUNKNOWN(PDMACHANNEL(this)));
    }
    else if (IsEqualGUIDAligned(Interface, IID_IDmaChannel))
    {
        *Object = PVOID(PDMACHANNEL(this));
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
CDmaChannelSB16::Init
(
    IN  PDEVICE_OBJECT  FunctionalDeviceObject,
    IN  ULONG           DmaChannel,
    IN  ULONG           MaximumSize
)
{
    DEVICE_DESCRIPTION desc;
    PDEVICE_OBJECT     pdo;

    m_FunctionalDeviceObject = FunctionalDeviceObject;
    m_MaximumSize = MaximumSize;
    KeInitializeEvent(&m_ChannelEvent, NotificationEvent, FALSE);

    RtlZeroMemory(&desc, sizeof(desc));
    desc.Version            = DEVICE_DESCRIPTION_VERSION;
    desc.Master             = FALSE;
    desc.ScatterGather      = FALSE;
    desc.DemandMode         = FALSE;
    desc.AutoInitialize     = TRUE;
    desc.Dma32BitAddresses  = FALSE;
    desc.IgnoreCount        = FALSE;
    desc.Dma64BitAddresses  = FALSE;
    desc.InterfaceType      = Isa;
    desc.DmaChannel         = DmaChannel;
    desc.DmaWidth           = (DmaChannel >= 4) ? Width16Bits : Width8Bits;
    desc.DmaSpeed           = Compatible;
    desc.MaximumLength      = MaximumSize;

    //
    // 1. Through the device stack (the normal way). For a root-enumerated
    //    device (installed with "Add legacy hardware", e.g. in a VM) the root
    //    bus offers no DMA interface, and IoGetDmaAdapter replaces the
    //    interface type with the root bus's legacy bus type, which the 64-bit
    //    HAL does not accept for 8237 slave DMA.
    // 2-4. Straight to the HAL (no PDO), with the ISA description as given,
    //    then as a version 1 description, then as an Internal-bus device.
    //
    ULONG path = 0;

    pdo = IoGetDeviceAttachmentBaseRef(FunctionalDeviceObject);
    if (pdo)
    {
        m_DmaAdapter = IoGetDmaAdapter(pdo, &desc, &m_NumberOfMapRegisters);
        ObDereferenceObject(pdo);
        if (m_DmaAdapter)
        {
            path = 1;
        }
    }
    if (!m_DmaAdapter)
    {
        DEVICE_DESCRIPTION d2 = desc;
        d2.BusNumber = 0;
        m_DmaAdapter = IoGetDmaAdapter(NULL, &d2, &m_NumberOfMapRegisters);
        if (m_DmaAdapter)
        {
            path = 2;
        }
    }
    if (!m_DmaAdapter)
    {
        DEVICE_DESCRIPTION d3 = desc;
        d3.Version = DEVICE_DESCRIPTION_VERSION1;
        d3.BusNumber = 0;
        m_DmaAdapter = IoGetDmaAdapter(NULL, &d3, &m_NumberOfMapRegisters);
        if (m_DmaAdapter)
        {
            path = 3;
        }
    }
    if (!m_DmaAdapter)
    {
        DEVICE_DESCRIPTION d4 = desc;
        d4.InterfaceType = Internal;
        d4.BusNumber = 0;
        m_DmaAdapter = IoGetDmaAdapter(NULL, &d4, &m_NumberOfMapRegisters);
        if (m_DmaAdapter)
        {
            path = 4;
        }
    }

    m_Channel = DmaChannel;

    if (!m_DmaAdapter)
    {
        // 5. Program the 8237 directly. PnP assigned this channel to the
        //    device, so nothing else in Windows owns it.
        if (DmaChannel > 7 || DmaChannel == 4)
        {
            RecordDmaPath(DmaChannel, 0, 0);
            return STATUS_ADAPTER_HARDWARE_ERROR;
        }
        m_Direct = TRUE;
        m_NumberOfMapRegisters = 0;
        path = 5;
        Mask8237();
    }

    RecordDmaPath(DmaChannel, path, m_NumberOfMapRegisters);

    SB16_DBG(("sb16vx: DMA %u adapter %p (path %u), %u map registers\n",
              DmaChannel, m_DmaAdapter, path, m_NumberOfMapRegisters));
    return STATUS_SUCCESS;
}

/*****************************************************************************
 * RecordDmaPath
 *
 * Diagnostics in the driver key: SB16DmaPathChN = which way of getting the
 * DMA adapter worked for channel N (1 = device stack, 2-4 = HAL fallbacks,
 * 5 = direct 8237 programming, 0 = none), SB16DmaMapRegsChN = map registers
 * granted.
 */
void
CDmaChannelSB16::RecordDmaPath(IN ULONG DmaChannel, IN ULONG Path, IN ULONG MapRegisters)
{
    PREGISTRYKEY key = NULL;

    if (!NT_SUCCESS(PcNewRegistryKey(&key, NULL, DriverRegistryKey, KEY_ALL_ACCESS,
                                     m_FunctionalDeviceObject, NULL, NULL, 0, NULL)))
    {
        return;
    }

    WCHAR pathName[] = L"SB16DmaPathCh0";
    WCHAR regsName[] = L"SB16DmaMapRegsCh0";
    pathName[13] = (WCHAR)(L'0' + (DmaChannel & 7));
    regsName[16] = (WCHAR)(L'0' + (DmaChannel & 7));

    UNICODE_STRING name;
    RtlInitUnicodeString(&name, pathName);
    key->SetValueKey(&name, REG_DWORD, &Path, sizeof(Path));
    RtlInitUnicodeString(&name, regsName);
    key->SetValueKey(&name, REG_DWORD, &MapRegisters, sizeof(MapRegisters));

    key->Release();
}

STDMETHODIMP_(NTSTATUS)
CDmaChannelSB16::AllocateBuffer
(
    IN  ULONG               BufferSize,
    IN  PPHYSICAL_ADDRESS   PhysicalAddressConstraint OPTIONAL
)
{
    UNREFERENCED_PARAMETER(PhysicalAddressConstraint);

    if (m_CommonVa)
    {
        return STATUS_DEVICE_BUSY;
    }
    if (BufferSize == 0 || BufferSize > m_MaximumSize || BufferSize > ISA_DMA_BOUNDARY / 2)
    {
        return STATUS_INVALID_PARAMETER;
    }

    // ISA DMA buffers must be physically contiguous below 16 MB, which is
    // scarce on 64-bit Windows with a lot of RAM once the system has booted.
    // Try the requested size first, then smaller ones (the stream adapts to
    // whatever size the channel ends up with).
    ULONG skip = 0;
    for (;;)
    {
        // Exact size first; only if it straddles a 64 KB boundary, retry with
        // twice the size so a window that does not cross one always fits.
        for (ULONG pass = 0; pass < 2 && !m_CommonVa; pass++)
        {
            m_CommonSize = (pass == 0) ? BufferSize : BufferSize * 2;
            AllocCommon();
            if (!m_CommonVa)
            {
                continue;
            }

            ULONG offsetInPage = m_CommonPa.LowPart & (ISA_DMA_BOUNDARY - 1);
            skip = 0;
            if (offsetInPage + BufferSize > ISA_DMA_BOUNDARY)
            {
                if (pass == 0)
                {
                    FreeCommon();
                    continue;
                }
                skip = ISA_DMA_BOUNDARY - offsetInPage;
            }
        }

        if (m_CommonVa)
        {
            break;
        }
        if (BufferSize <= PAGE_SIZE)
        {
            m_CommonSize = 0;
            SB16_DBG(("sb16vx: no ISA DMA buffer available below 16 MB\n"));
            return STATUS_INSUFFICIENT_RESOURCES;
        }
        BufferSize /= 2;
    }

    SB16_DBG(("sb16vx: DMA buffer %u bytes at PA %08x\n", BufferSize, m_CommonPa.LowPart + skip));

    m_BufferVa = (PUCHAR)m_CommonVa + skip;
    m_BufferPa.QuadPart = m_CommonPa.QuadPart + skip;
    m_AllocatedSize = BufferSize;
    m_BufferSize = BufferSize;

    // The MDL is only needed for the HAL's MapTransfer.
    if (!m_Direct)
    {
        m_Mdl = IoAllocateMdl(m_BufferVa, BufferSize, FALSE, FALSE, NULL);
        if (!m_Mdl)
        {
            FreeBuffer();
            return STATUS_INSUFFICIENT_RESOURCES;
        }
        MmBuildMdlForNonPagedPool(m_Mdl);
    }

    RtlZeroMemory(m_BufferVa, BufferSize);
    return STATUS_SUCCESS;
}

/*****************************************************************************
 * AllocCommon / FreeCommon
 *
 * m_CommonSize bytes of DMA memory, either from the HAL adapter or, for direct
 * 8237 programming, contiguous memory below 16 MB that does not cross a DMA
 * page (64 KB for 8-bit channels, 128 KB for 16-bit channels).
 */
void
CDmaChannelSB16::AllocCommon(void)
{
    if (!m_Direct)
    {
        m_CommonVa = m_DmaAdapter->DmaOperations->AllocateCommonBuffer(m_DmaAdapter,
                                                                        m_CommonSize,
                                                                        &m_CommonPa,
                                                                        FALSE);
        return;
    }

    PHYSICAL_ADDRESS low, high, boundary;
    low.QuadPart      = 0;
    high.QuadPart     = ISA_DMA_HIGHEST;
    boundary.QuadPart = ISA_DMA_BOUNDARY;   // 64 KB also satisfies 16-bit channels
    m_CommonVa = MmAllocateContiguousMemorySpecifyCache(m_CommonSize, low, high, boundary, MmNonCached);
    if (m_CommonVa)
    {
        m_CommonPa = MmGetPhysicalAddress(m_CommonVa);
    }
}

void
CDmaChannelSB16::FreeCommon(void)
{
    if (!m_CommonVa)
    {
        return;
    }
    if (m_Direct)
    {
        MmFreeContiguousMemorySpecifyCache(m_CommonVa, m_CommonSize, MmNonCached);
    }
    else
    {
        m_DmaAdapter->DmaOperations->FreeCommonBuffer(m_DmaAdapter, m_CommonSize,
                                                      m_CommonPa, m_CommonVa, FALSE);
    }
    m_CommonVa = NULL;
}

STDMETHODIMP_(void)
CDmaChannelSB16::FreeBuffer(void)
{
    if (m_Mdl)
    {
        IoFreeMdl(m_Mdl);
        m_Mdl = NULL;
    }
    FreeCommon();
    m_BufferVa = NULL;
    m_AllocatedSize = 0;
    m_BufferSize = 0;
}

IO_ALLOCATION_ACTION
CDmaChannelSB16::AdapterControl
(
    IN  PDEVICE_OBJECT  DeviceObject,
    IN  PIRP            Irp,
    IN  PVOID           MapRegisterBase,
    IN  PVOID           Context
)
{
    UNREFERENCED_PARAMETER(DeviceObject);
    UNREFERENCED_PARAMETER(Irp);

    CDmaChannelSB16 *that = (CDmaChannelSB16 *)Context;
    that->m_MapRegisterBase = MapRegisterBase;
    KeSetEvent(&that->m_ChannelEvent, 0, FALSE);

    // Slave DMA: keep the channel until FreeAdapterChannel.
    return KeepObject;
}

NTSTATUS
CDmaChannelSB16::Start(IN BOOLEAN WriteToDevice)
{
    NTSTATUS      ntStatus;
    KIRQL         oldIrql;
    LARGE_INTEGER timeout;

    if (m_Active)
    {
        return STATUS_SUCCESS;
    }
    if (!m_BufferVa || m_BufferSize == 0 || (!m_Direct && !m_Mdl))
    {
        return STATUS_INVALID_DEVICE_STATE;
    }

    if (m_Direct)
    {
        Program8237(WriteToDevice);
        m_WriteToDevice = WriteToDevice;
        m_Active = TRUE;
        return STATUS_SUCCESS;
    }

    ULONG mapRegisters = ADDRESS_AND_SIZE_TO_SPAN_PAGES(m_BufferVa, m_BufferSize);
    if (mapRegisters > m_NumberOfMapRegisters)
    {
        mapRegisters = m_NumberOfMapRegisters;
    }

    KeClearEvent(&m_ChannelEvent);

    KeRaiseIrql(DISPATCH_LEVEL, &oldIrql);
    ntStatus = m_DmaAdapter->DmaOperations->AllocateAdapterChannel(m_DmaAdapter,
                                                                   m_FunctionalDeviceObject,
                                                                   mapRegisters,
                                                                   AdapterControl,
                                                                   this);
    KeLowerIrql(oldIrql);

    if (!NT_SUCCESS(ntStatus))
    {
        return ntStatus;
    }

    timeout.QuadPart = -10LL * 1000 * 1000;     // 1 second
    ntStatus = KeWaitForSingleObject(&m_ChannelEvent, Executive, KernelMode, FALSE, &timeout);
    if (ntStatus == STATUS_TIMEOUT)
    {
        // The callback will still run eventually; nothing better to do than fail.
        return STATUS_DEVICE_BUSY;
    }

    ULONG length = m_BufferSize;
    m_DmaAdapter->DmaOperations->MapTransfer(m_DmaAdapter,
                                             m_Mdl,
                                             m_MapRegisterBase,
                                             MmGetMdlVirtualAddress(m_Mdl),
                                             &length,
                                             WriteToDevice);
    if (length != m_BufferSize)
    {
        SB16_DBG(("sb16vx: MapTransfer mapped %u of %u bytes\n", length, m_BufferSize));
    }

    m_WriteToDevice = WriteToDevice;
    m_Active = TRUE;
    return STATUS_SUCCESS;
}

void
CDmaChannelSB16::Stop(void)
{
    KIRQL oldIrql;

    if (!m_Active)
    {
        return;
    }

    if (m_Direct)
    {
        Mask8237();
        m_Active = FALSE;
        return;
    }

    m_DmaAdapter->DmaOperations->FlushAdapterBuffers(m_DmaAdapter,
                                                     m_Mdl,
                                                     m_MapRegisterBase,
                                                     MmGetMdlVirtualAddress(m_Mdl),
                                                     m_BufferSize,
                                                     m_WriteToDevice);

    KeRaiseIrql(DISPATCH_LEVEL, &oldIrql);
    m_DmaAdapter->DmaOperations->FreeAdapterChannel(m_DmaAdapter);
    KeLowerIrql(oldIrql);

    m_MapRegisterBase = NULL;
    m_Active = FALSE;
}

ULONG
CDmaChannelSB16::ReadCounter(void)
{
    if (!m_Active)
    {
        return 0;
    }
    if (m_Direct)
    {
        return ReadCount8237();
    }
    return m_DmaAdapter->DmaOperations->ReadDmaCounter(m_DmaAdapter);
}

STDMETHODIMP_(ULONG)
CDmaChannelSB16::TransferCount(void)
{
    return m_MaximumSize;
}

STDMETHODIMP_(ULONG)
CDmaChannelSB16::MaximumBufferSize(void)
{
    return m_MaximumSize;
}

STDMETHODIMP_(ULONG)
CDmaChannelSB16::AllocatedBufferSize(void)
{
    return m_AllocatedSize;
}

STDMETHODIMP_(ULONG)
CDmaChannelSB16::BufferSize(void)
{
    return m_BufferSize;
}

STDMETHODIMP_(void)
CDmaChannelSB16::SetBufferSize(IN ULONG BufferSize)
{
    if (BufferSize > m_AllocatedSize)
    {
        BufferSize = m_AllocatedSize;
    }
    m_BufferSize = BufferSize;
}

STDMETHODIMP_(PVOID)
CDmaChannelSB16::SystemAddress(void)
{
    return m_BufferVa;
}

STDMETHODIMP_(PHYSICAL_ADDRESS)
CDmaChannelSB16::PhysicalAddress(void)
{
    return m_BufferPa;
}

STDMETHODIMP_(PADAPTER_OBJECT)
CDmaChannelSB16::GetAdapterObject(void)
{
    return (PADAPTER_OBJECT)m_DmaAdapter;
}

STDMETHODIMP_(void)
CDmaChannelSB16::CopyTo(IN PVOID Destination, IN PVOID Source, IN ULONG ByteCount)
{
    RtlCopyMemory(Destination, Source, ByteCount);
}

STDMETHODIMP_(void)
CDmaChannelSB16::CopyFrom(IN PVOID Destination, IN PVOID Source, IN ULONG ByteCount)
{
    RtlCopyMemory(Destination, Source, ByteCount);
}
