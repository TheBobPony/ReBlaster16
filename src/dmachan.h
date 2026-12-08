/*++

Module Name:
    dmachan.h

Abstract:
    IDmaChannel implementation for ISA system (8237) DMA.

    Starting with Windows Vista, PortCls no longer implements slave DMA
    channels (IPortWaveCyclic::NewSlaveDmaChannel). This object programs the
    ISA DMA controller through the HAL DMA adapter interface instead
    (IoGetDmaAdapter / AllocateAdapterChannel / MapTransfer / ReadDmaCounter)
    and hands PortCls a plain IDmaChannel for the cyclic buffer.

--*/

#ifndef _SB16_DMACHAN_H_
#define _SB16_DMACHAN_H_

#include "common.h"

class CDmaChannelSB16 :
    public IDmaChannel,
    public CUnknown
{
private:
    PDEVICE_OBJECT      m_FunctionalDeviceObject;
    PDMA_ADAPTER        m_DmaAdapter;
    ULONG               m_NumberOfMapRegisters;
    ULONG               m_MaximumSize;

    PVOID               m_CommonVa;         // whole allocation
    PHYSICAL_ADDRESS    m_CommonPa;
    ULONG               m_CommonSize;

    PVOID               m_BufferVa;         // DMA window (no 64 KB crossing)
    PHYSICAL_ADDRESS    m_BufferPa;
    ULONG               m_AllocatedSize;
    ULONG               m_BufferSize;
    PMDL                m_Mdl;

    PVOID               m_MapRegisterBase;
    KEVENT              m_ChannelEvent;
    BOOLEAN             m_Active;
    BOOLEAN             m_WriteToDevice;

    // Direct 8237 programming, used when the HAL hands out no ISA DMA adapter
    // (64-bit Windows with a root-enumerated device, e.g. in a VM).
    BOOLEAN             m_Direct;
    ULONG               m_Channel;

    void RecordDmaPath(IN ULONG DmaChannel, IN ULONG Path, IN ULONG MapRegisters);
    void AllocCommon(void);
    void FreeCommon(void);
    void Program8237(IN BOOLEAN WriteToDevice);
    void Mask8237(void);
    ULONG ReadCount8237(void);

    static IO_ALLOCATION_ACTION AdapterControl
    (
        IN  PDEVICE_OBJECT  DeviceObject,
        IN  PIRP            Irp,
        IN  PVOID           MapRegisterBase,
        IN  PVOID           Context
    );

public:
    DECLARE_STD_UNKNOWN();
    DEFINE_STD_CONSTRUCTOR(CDmaChannelSB16);
    ~CDmaChannelSB16();

    NTSTATUS Init
    (
        IN  PDEVICE_OBJECT  FunctionalDeviceObject,
        IN  ULONG           DmaChannel,
        IN  ULONG           MaximumSize
    );

    // Transfer control (PASSIVE_LEVEL).
    NTSTATUS Start(IN BOOLEAN WriteToDevice);
    void     Stop(void);

    // Bytes remaining in the current pass of the auto-init buffer (<= DISPATCH_LEVEL).
    ULONG    ReadCounter(void);

    // IDmaChannel
    STDMETHODIMP_(NTSTATUS) AllocateBuffer(IN ULONG BufferSize, IN PPHYSICAL_ADDRESS PhysicalAddressConstraint OPTIONAL);
    STDMETHODIMP_(void) FreeBuffer(void);
    STDMETHODIMP_(ULONG) TransferCount(void);
    STDMETHODIMP_(ULONG) MaximumBufferSize(void);
    STDMETHODIMP_(ULONG) AllocatedBufferSize(void);
    STDMETHODIMP_(ULONG) BufferSize(void);
    STDMETHODIMP_(void) SetBufferSize(IN ULONG BufferSize);
    STDMETHODIMP_(PVOID) SystemAddress(void);
    STDMETHODIMP_(PHYSICAL_ADDRESS) PhysicalAddress(void);
    STDMETHODIMP_(PADAPTER_OBJECT) GetAdapterObject(void);
    STDMETHODIMP_(void) CopyTo(IN PVOID Destination, IN PVOID Source, IN ULONG ByteCount);
    STDMETHODIMP_(void) CopyFrom(IN PVOID Destination, IN PVOID Source, IN ULONG ByteCount);
};

#endif // _SB16_DMACHAN_H_
