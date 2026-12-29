"""MS-PL. Maintenance tool: regenerate the reviewable, pinned-source patch.

Not run by prepare.py. Each edit has an exact unique anchor and fails on drift.
"""
from pathlib import Path
import difflib
import subprocess

HERE = Path(__file__).resolve().parent
REPO = HERE.parents[1] / '.deps/windows-driver-samples'
REV = '2dc3fd3a0cc84a2933f2194e7ec0871584979071'
ROOT = 'audio/sysvad/'
patches = []

def read(name):
    return subprocess.check_output(['git', '-C', str(REPO), 'show', f'{REV}:{ROOT}{name}']).decode('utf-8-sig')

def one(s, old, new=''):
    assert s.count(old) == 1, (old[:100], s.count(old))
    return s.replace(old, new)

def span(s, first, after, new=''):
    assert s.count(first) == 1, first
    a = s.index(first)
    b = s.index(after, a)
    return s[:a] + new + s[b:]

def save(name, old, new):
    assert old != new
    patches.extend(difflib.unified_diff(old.splitlines(True), new.splitlines(True),
                    fromfile='a/'+name, tofile='b/'+name, n=4))

def unsupported_helper(s, name, parameters):
    signature = 'NTSTATUS CMiniportWaveRT::' + name + '('
    assert s.count(signature) == 1, signature
    start = s.index('\n{', s.index(signature))
    end = s.index('\n}', start) + 2
    body = '\n{\n    PAGED_CODE();\n'
    body += '    // AURA has no hardware volume, mute or peak meter.\n'
    for parameter in parameters:
        body += '    UNREFERENCED_PARAMETER(' + parameter + ');\n'
    body += '    return STATUS_NOT_SUPPORTED;\n}'
    return s[:start] + body + s[end:]

name = 'EndpointsCommon/minwavertstream.cpp'
old = s = read(name)
s = span(s, 'NTSTATUS CMiniportWaveRTStream::ReadRegistrySettings()',
         'NTSTATUS\nCMiniportWaveRTStream::Init')
s = span(s, '    m_ulHostCaptureToneFrequency =',
         '#if defined(SYSVAD_BTH_BYPASS) || defined(SYSVAD_USB_SIDEBAND)')
s = span(s, '    if (m_bCapture)\n    {\n        ReadRegistrySettings();',
         '    //\n    // Register this stream.',
         '    // AURA sink: no capture synthesis and no render sample export.\n\n')
s = span(s, '    else if (IsEqualGUIDAligned(Interface, IID_IMiniportStreamAudioEngineNode))',
         '    else if (IsEqualGUIDAligned(Interface, IID_IDrmAudioStream))',
         '    // No hardware audio engine: do not expose per-stream HW controls.\n')
s = span(s, '    if (!m_bCapture && !g_DoNotCreateDataFiles)\n    {',
         '    PHYSICAL_ADDRESS highAddress;',
         '    // No file-output staging allocation.\n\n')
s = one(s, '''            // Wait until all work items are completed.
            if (!m_bCapture && !g_DoNotCreateDataFiles)
            {
                m_SaveData.WaitAllWorkItems();
            }
''')
s = one(s, '''    if (m_bCapture)
    {
        // Write sine wave to buffer.
        WriteBytes(ByteDisplacement);
    }
    else
    {
''', '''    // Only render streams are constructible. Consume time, not samples:
    // Windows software loopback copies the real engine mix above this sink.
    NT_ASSERT(!m_bCapture);
    {
''')
s = one(s, '''        if (!g_DoNotCreateDataFiles)
        {
            // Read from buffer and write to a file.
            ReadBytes(ByteDisplacement);
        }
''')
s = span(s, 'VOID CMiniportWaveRTStream::WriteBytes',
         '//=============================================================================\n#pragma code_seg("PAGE")\nSTDMETHODIMP_(NTSTATUS) \nCMiniportWaveRTStream::SetContentId')
s = one(s, '''    //
    // SYSVAD writes each stream seperately to disk. If the rights for this
    // stream indicates that the stream is CopyProtected, stop writing to disk.
    //
    m_SaveData.Disable(drmRights->CopyProtect);
''', '    UNREFERENCED_PARAMETER(drmRights); // No sample export in this sink.\n')
s = one(s, '    //    ntStatus = m_SaveData.SetDataFormat(Format);\n')
# Timing fixes are maintained against pinned upstream, never only generated code.
s = span(s, '#pragma code_seg("PAGE")\nNTSTATUS CMiniportWaveRTStream::RegisterNotificationEvent',
         '//=============================================================================\n#pragma code_seg("PAGE")\nNTSTATUS CMiniportWaveRTStream::GetClockRegister',
         '''// These methods enter at PASSIVE_LEVEL, but the notification list is
// shared with TimerNotifyRT at DISPATCH_LEVEL.
#pragma code_seg()
NTSTATUS CMiniportWaveRTStream::RegisterNotificationEvent
(
    _In_ PKEVENT NotificationEvent_
)
{
    PAGED_CODE();

    auto* entry = static_cast<NotificationListEntry*>(ExAllocatePool2(
        POOL_FLAG_NON_PAGED, sizeof(NotificationListEntry), MINWAVERTSTREAM_POOLTAG));
    if (!entry)
        return STATUS_INSUFFICIENT_RESOURCES;
    entry->NotificationEvent = NotificationEvent_;

    KIRQL oldIrql;
    KeAcquireSpinLock(&m_PositionSpinLock, &oldIrql);
    for (auto* link = m_NotificationList.Flink; link != &m_NotificationList; link = link->Flink)
    {
        const auto* current = CONTAINING_RECORD(link, NotificationListEntry, ListEntry);
        if (current->NotificationEvent == NotificationEvent_)
        {
            KeReleaseSpinLock(&m_PositionSpinLock, oldIrql);
            ExFreePoolWithTag(entry, MINWAVERTSTREAM_POOLTAG);
            return STATUS_UNSUCCESSFUL;
        }
    }
    InsertTailList(&m_NotificationList, &entry->ListEntry);
    KeReleaseSpinLock(&m_PositionSpinLock, oldIrql);
    return STATUS_SUCCESS;
}

NTSTATUS CMiniportWaveRTStream::UnregisterNotificationEvent
(
    _In_ PKEVENT NotificationEvent_
)
{
    PAGED_CODE();

    KIRQL oldIrql;
    KeAcquireSpinLock(&m_PositionSpinLock, &oldIrql);
    for (auto* link = m_NotificationList.Flink; link != &m_NotificationList; link = link->Flink)
    {
        auto* entry = CONTAINING_RECORD(link, NotificationListEntry, ListEntry);
        if (entry->NotificationEvent == NotificationEvent_)
        {
            RemoveEntryList(link);
            KeReleaseSpinLock(&m_PositionSpinLock, oldIrql);
            ExFreePoolWithTag(entry, MINWAVERTSTREAM_POOLTAG);
            return STATUS_SUCCESS;
        }
    }
    KeReleaseSpinLock(&m_PositionSpinLock, oldIrql);
    return STATUS_NOT_FOUND;
}

''')
s = one(s, '    m_ulNotificationIntervalMs = 0;\n',
        '    m_Timing.stop();\n    m_ullPacketFrames = 0;\n')
# The render sink never reads its samples. Leave the MDL with PortCls without
# reserving a second mapping or imposing a hardware DMA address limit.
s = one(s, '\n    m_pDmaBuffer = NULL;\n', '\n')
assert s.count('    highAddress.HighPart = 0;\n    highAddress.LowPart = MAXULONG;\n') == 2
s = s.replace('    highAddress.HighPart = 0;\n    highAddress.LowPart = MAXULONG;\n',
              '    highAddress.QuadPart = MAXLONGLONG;\n')
mapping = '    m_pDmaBuffer = (BYTE*)m_pPortStream->MapAllocatedPages(pBufferMdl, MmCached);\n'
assert s.count(mapping) == 2
for allocation in ('AllocateBufferWithNotification', 'AllocateAudioBuffer'):
    start = s.index('    // From MSDN:', s.index('NTSTATUS CMiniportWaveRTStream::' + allocation))
    end = s.index(mapping, start) + len(mapping)
    s = s[:start] + s[end:]
unmap = '''        if (m_pDmaBuffer != NULL)
        {
            m_pPortStream->UnmapAllocatedPages(m_pDmaBuffer, Mdl_);
            m_pDmaBuffer = NULL;
        }
'''
assert s.count(unmap) == 2
s = s.replace(unmap, '')
s = span(s, '    else if (IsEqualGUIDAligned(Interface, IID_IMiniportWaveRTInputStream)',
         '    else if (IsEqualGUIDAligned(Interface, IID_IMiniportWaveRTOutputStream)')
s = span(s, '// CMiniportWaveRTStream::GetReadPacket',
         '#pragma code_seg()\n_IRQL_requires_max_(PASSIVE_LEVEL)\nNTSTATUS CMiniportWaveRTStream::SetWritePacket',
         '''// The class still implements the inherited virtual method, but the
// render-only endpoint never exposes the capture stream interface.
#pragma code_seg()
_IRQL_requires_max_(PASSIVE_LEVEL)
NTSTATUS CMiniportWaveRTStream::GetReadPacket
(
    _Out_ ULONG* PacketNumber,
    _Out_ DWORD* Flags,
    _Out_ ULONG64* PerformanceCounterValue,
    _Out_ BOOL* MoreData
)
{
    UNREFERENCED_PARAMETER(PacketNumber);
    UNREFERENCED_PARAMETER(Flags);
    UNREFERENCED_PARAMETER(PerformanceCounterValue);
    UNREFERENCED_PARAMETER(MoreData);
    return STATUS_NOT_SUPPORTED;
}

''')
s = span(s, '    ULONG ulBufferDurationMs = 0;', '    // No file-output staging allocation.', '''    ULONGLONG packetFrames, delayHns;
    LARGE_INTEGER frequency;
    KeQueryPerformanceCounter(&frequency);
    if (!aura_driver::bufferContract(RequestedSize_, NotificationCount_,
            m_pWfExt->Format.nBlockAlign, m_pWfExt->Format.nSamplesPerSec, packetFrames)
        || frequency.QuadPart <= 0
        || !aura_driver::Clock{}.nextDelay(static_cast<ULONGLONG>(frequency.QuadPart),
            m_pWfExt->Format.nSamplesPerSec, packetFrames, delayHns))
        return STATUS_INVALID_PARAMETER;

''')
s = one(s, '''    ulBufferDurationMs = (RequestedSize_ * 1000) / m_ulDmaMovementRate;
    m_ulNotificationIntervalMs = ulBufferDurationMs / NotificationCount_;
''', '    m_ullPacketFrames = packetFrames;\n')
# Both buffer-free paths have the same reset contract.
assert s.count('    m_ulNotificationsPerBuffer = 0;\n') == 4
s = s.replace('    m_ulNotificationsPerBuffer = 0;\n',
              '    m_ulNotificationsPerBuffer = 0;\n    m_ullPacketFrames = 0;\n')
a = s.index('    NTSTATUS ntStatus;\n', s.index('NTSTATUS CMiniportWaveRTStream::SetWritePacket'))
b = s.index('\n}\n', a)
s = s[:a] + '''    if (!m_ulNotificationsPerBuffer) return STATUS_NOT_SUPPORTED;
    if (Flags & ~KSSTREAM_HEADER_OPTIONSF_ENDOFSTREAM) return STATUS_INVALID_PARAMETER;
    KIRQL oldIrql;
    KeAcquireSpinLock(&m_PositionSpinLock, &oldIrql);
    NTSTATUS status = STATUS_SUCCESS;
    if (m_bEoSReceived) status = STATUS_INVALID_DEVICE_STATE;
    else {
        if (m_KsState == KSSTATE_RUN) UpdatePosition(KeQueryPerformanceCounter(NULL));
        ULONGLONG absolutePacket = 0, target = 0;
        if (m_Timing.failed || !m_Timing.expectedPacket(m_ullPacketFrames,
                m_KsState == KSSTATE_RUN, absolutePacket)) status = STATUS_INTEGER_OVERFLOW;
        else {
            const ULONG delta = PacketNumber - static_cast<ULONG>(absolutePacket);
            if (delta) status = (delta & 0x80000000u) ? STATUS_DATA_LATE_ERROR : STATUS_DATA_OVERRUN;
            else if ((Flags & KSSTREAM_HEADER_OPTIONSF_ENDOFSTREAM)
                && !m_Timing.packetTarget(absolutePacket, m_ullPacketFrames,
                    EosPacketLength, m_pWfExt->Format.nBlockAlign, target))
                status = STATUS_INVALID_PARAMETER;
            else {
                const ULONG packetSize = m_ulDmaBufferSize / m_ulNotificationsPerBuffer;
                ULONG position = static_cast<ULONG>(absolutePacket % m_ulNotificationsPerBuffer) * packetSize;
                if (Flags & KSSTREAM_HEADER_OPTIONSF_ENDOFSTREAM) position += EosPacketLength;
                status = SetCurrentWritePositionInternal(position);
                if (NT_SUCCESS(status)) {
                    m_ulLastOsWritePacket = PacketNumber;
                    if (Flags & KSSTREAM_HEADER_OPTIONSF_ENDOFSTREAM) {
                        m_Timing.setEos(target);
                        m_bEoSReceived = TRUE;
                        // Timer (or the next position query) completes an empty EOS too.
                    }
                }
            }
        }
    }
    KeReleaseSpinLock(&m_PositionSpinLock, oldIrql);
    return status;''' + s[b:]
s = one(s, '''            KeAcquireSpinLock(&m_PositionSpinLock, &oldIrql);
            // Reset DMA
''', '''            // Freeze the state before cancel/drain, so an in-flight callback
            // cannot rearm a one-shot timer into the new STOP epoch.
            KeAcquireSpinLock(&m_PositionSpinLock, &oldIrql);
            m_KsState = KSSTATE_STOP;
            KeReleaseSpinLock(&m_PositionSpinLock, oldIrql);
            ExCancelTimer(m_pNotificationTimer, NULL);
            KeFlushQueuedDpcs();
            KeAcquireSpinLock(&m_PositionSpinLock, &oldIrql);
            // Reset DMA and every fractional time / notification epoch.
            m_Timing.stop();
            m_ullDmaTimeStamp = m_ullLastDPCTimeStamp = 0;
            m_hnsElapsedTimeCarryForward = m_hnsDPCTimeCarryForward = 0;
            m_byteDisplacementCarryForward = 0;
''')
s = span(s, '                // Pause DMA\n', '#if defined(SYSVAD_BTH_BYPASS) || defined(SYSVAD_USB_SIDEBAND)', '''                // Freeze position and phase before canceling a one-shot timer.
                // A queued DPC sees PAUSE and cannot rearm after cancellation.
                KeAcquireSpinLock(&m_PositionSpinLock, &oldIrql);
                UpdatePosition(KeQueryPerformanceCounter(NULL));
                m_KsState = KSSTATE_PAUSE;
                KeReleaseSpinLock(&m_PositionSpinLock, oldIrql);
                ExCancelTimer(m_pNotificationTimer, NULL);
                KeFlushQueuedDpcs();

''')
s = span(s, '            ullPerfCounterTemp = KeQueryPerformanceCounter',
         '            break;\n', '''            KeAcquireSpinLock(&m_PositionSpinLock, &oldIrql);
            ullPerfCounterTemp = KeQueryPerformanceCounter(&m_ullPerformanceCounterFrequency);
            m_Timing.resume(static_cast<ULONGLONG>(ullPerfCounterTemp.QuadPart));
            m_KsState = KSSTATE_RUN;
            if (m_ulNotificationsPerBuffer && m_Timing.needsTimer()) {
                ULONGLONG delayHns;
                const auto armQpc = KeQueryPerformanceCounter(NULL);
                if (armQpc.QuadPart < 0 || m_ullPerformanceCounterFrequency.QuadPart <= 0
                    || !m_Timing.nextDelayFrom(static_cast<ULONGLONG>(armQpc.QuadPart),
                        static_cast<ULONGLONG>(m_ullPerformanceCounterFrequency.QuadPart),
                        m_pWfExt->Format.nSamplesPerSec, m_ullPacketFrames, delayHns)) {
                    m_Timing.failed = true;
                    ntStatus = STATUS_INTEGER_OVERFLOW;
                    m_KsState = KSSTATE_PAUSE;
                } else ExSetTimer(m_pNotificationTimer, -static_cast<LONGLONG>(delayHns), 0, NULL);
            }
            KeReleaseSpinLock(&m_PositionSpinLock, oldIrql);

''')
# Preserve the error state selected above rather than unconditionally RUN.
s = one(s, '    m_KsState = State_;\n', '''    KeAcquireSpinLock(&m_PositionSpinLock, &oldIrql);
    if (NT_SUCCESS(ntStatus)) m_KsState = State_;
    KeReleaseSpinLock(&m_PositionSpinLock, oldIrql);
''')
a = s.index('    // Convert ticks to 100ns units.', s.index('VOID CMiniportWaveRTStream::UpdatePosition'))
b = s.index('\n}\n', a)
s = s[:a] + '''    if (!m_ulDmaBufferSize || m_ullPerformanceCounterFrequency.QuadPart <= 0
        || ilQPC.QuadPart < 0 || !m_Timing.advance(static_cast<ULONGLONG>(ilQPC.QuadPart),
            static_cast<ULONGLONG>(m_ullPerformanceCounterFrequency.QuadPart),
            m_pWfExt->Format.nSamplesPerSec, m_pWfExt->Format.nBlockAlign, m_ullPacketFrames)) {
        m_Timing.failed = true;
        return;
    }
    m_ullPresentationPosition = m_Timing.presentationFrames * m_pWfExt->Format.nBlockAlign;
    m_ullLinearPosition = m_Timing.linearFrames * m_pWfExt->Format.nBlockAlign;
    m_ullPlayPosition = m_ullWritePosition = m_ullLinearPosition % m_ulDmaBufferSize;
    m_llPacketCounter = static_cast<LONGLONG>(m_Timing.packets(m_ullPacketFrames));
    if (m_Timing.ended && !m_bLastBufferRendered) {
        m_bLastBufferRendered = TRUE;
        m_pMiniport->GetAdapterCommObj()->WriteEtwEvent(eMINIPORT_LAST_BUFFER_RENDERED,
            m_ullLinearPosition, m_ulCurrentWritePosition, 0, 0);
    }
''' + s[b:]
a = s.index('    // Convert ticks to 100ns units.', s.index('\nvoid\nTimerNotifyRT'))
b = s.index('#if defined(SYSVAD_BTH_BYPASS)', a)
s = s[:a] + '''    if (_this->m_KsState != KSSTATE_RUN) {
        KeReleaseSpinLock(&_this->m_PositionSpinLock, oldIrql);
        return;
    }
    _this->UpdatePosition(qpc);
    if (_this->m_Timing.failed) {
        ExCancelTimer(_this->m_pNotificationTimer, NULL);
        KeReleaseSpinLock(&_this->m_PositionSpinLock, oldIrql);
        return;
    }
    bufferCompleted = _this->m_Timing.packetsPending(_this->m_ullPacketFrames);

''' + s[b:]
# Queries can reach EOS before its DPC, so reached != notification emitted.
s = one(s, '        (bufferCompleted || _this->m_bLastBufferRendered))\n',
        '        (bufferCompleted || _this->m_Timing.terminalPending()))\n')
s = one(s, '''            leCurrent = leCurrent->Flink;
        }
    }

    if (_this->m_bLastBufferRendered)
''', '''            leCurrent = leCurrent->Flink;
        }
        // Every registered event was actually signaled under the position lock.
        // Neither position queries nor a canceled PAUSE callback consumes this.
        _this->m_Timing.commitNotifications(_this->m_ullPacketFrames);
    }

    if (_this->m_bLastBufferRendered)
''')
s = one(s, '''    if (_this->m_bLastBufferRendered)
    {
        ExCancelTimer(_this->m_pNotificationTimer, NULL);
    }
''', '''    // An EOS callback is a single attempt, including an empty event list.
    // Pending remains until an event is emitted; no 100ns polling loop.
    if (!_this->m_Timing.rearmAfterCallback()) ExCancelTimer(_this->m_pNotificationTimer, NULL);
    else {
        ULONGLONG delayHns;
        const auto armQpc = KeQueryPerformanceCounter(NULL);
        if (armQpc.QuadPart >= 0 && _this->m_Timing.nextDelayFrom(static_cast<ULONGLONG>(armQpc.QuadPart),
                static_cast<ULONGLONG>(_this->m_ullPerformanceCounterFrequency.QuadPart),
                _this->m_pWfExt->Format.nSamplesPerSec, _this->m_ullPacketFrames, delayHns))
            ExSetTimer(_this->m_pNotificationTimer, -static_cast<LONGLONG>(delayHns), 0, NULL);
        else {
            _this->m_Timing.failed = true;
            ExCancelTimer(_this->m_pNotificationTimer, NULL);
        }
    }
''')
# Queries report arithmetic rejection rather than silently returning stale data.
s = one(s, '    Position_->PlayOffset = m_ullPlayPosition;\n', '''    if (m_Timing.failed) {
        KeReleaseSpinLock(&m_PositionSpinLock, oldIrql);
        return STATUS_INTEGER_OVERFLOW;
    }
    Position_->PlayOffset = m_ullPlayPosition;
''')
s = one(s, '    *pPacketCount = LODWORD(m_llPacketCounter);\n', '''    if (m_Timing.failed) {
        KeReleaseSpinLock(&m_PositionSpinLock, oldIrql);
        return STATUS_INTEGER_OVERFLOW;
    }
    *pPacketCount = LODWORD(m_llPacketCounter);
''')
save(name, old, s)

name = 'EndpointsCommon/minwavertstream.h'
old = s = read(name)
s = one(s, '    BYTE*                       m_pDmaBuffer;\n')
s = one(s, '#include "savedata.h"\n#include "tonegenerator.h"\n')
s = one(s, '    CSaveData                   m_SaveData;\n    ToneGenerator               m_ToneGenerator;\n')
s = span(s, '    // Member variable as config params for tone generator\n    ULONG',
         '#if defined(SYSVAD_BTH_BYPASS) || defined(SYSVAD_USB_SIDEBAND)')
s = span(s, '    VOID WriteBytes\n', '    VOID UpdatePosition\n')
s = one(s, '    NTSTATUS ReadRegistrySettings();\n')
s = one(s, '#define _SYSVAD_MINWAVERTSTREAM_H_\n',
        '#define _SYSVAD_MINWAVERTSTREAM_H_\n#include "VirtualTiming.h"\n')
s = one(s, '    ULONG                       m_ulNotificationIntervalMs;\n',
        '    aura_driver::Clock          m_Timing;\n    ULONGLONG                   m_ullPacketFrames;\n')
save(name, old, s)

name = 'EndpointsCommon/minwavert.cpp'
old = s = read(name)
s = one(s, '''    kspPin = CONTAINING_RECORD(PropertyRequest->Instance, KSP_PIN, PinId);

    //
    // This method is valid only on streaming pins.
''', '''    kspPin = CONTAINING_RECORD(PropertyRequest->Instance, KSP_PIN, PinId);

    // AURA: validate the client-supplied pin before any pin-kind helper
    // indexes m_DeviceFormatsAndModes, including BASICSUPPORT requests.
    if (kspPin->PinId >= m_pMiniportPair->WaveDescriptor->PinCount
        || kspPin->PinId >= m_DeviceFormatsAndModesCount)
    {
        return STATUS_INVALID_PARAMETER;
    }

    //
    // This method is valid only on streaming pins.
''')
s = one(s, '    *OutStream = NULL;\n', '''    *OutStream = NULL;
    // AURA's only stream is render host pin 0. Reject capture, bridge and
    // out-of-range requests before generic helpers index the mode table.
    if (Capture || Pin != KSPIN_WAVE_RENDER3_SINK_SYSTEM)
    {
        return STATUS_INVALID_PARAMETER;
    }
''')
s = one(s, '        _Stream->m_SaveData.Disable(m_MixDrmRights.CopyProtect);\n',
         '        // No capture or file-output path exists in this derivative.\n')
s = one(s, '    // NonPagedPool(Nx) because of file saving.\n',
         '    // NonPagedPool(Nx) because notification callbacks run at DISPATCH_LEVEL.\n')
# The upstream comparator checks the stored format length instead of caller's.
# Bound every WAVEFORMAT access and reject an inconsistent DMA byte rate.
s = one(s, '    cPinFormats = GetPinSupportedDeviceFormats(_ulPin, &pPinFormats);\n', '''    const ULONG minimumFormatSize = sizeof(KSDATAFORMAT) + sizeof(WAVEFORMATEX);
    if (_pDataFormat->FormatSize < minimumFormatSize)
        return STATUS_INVALID_PARAMETER;
    const PWAVEFORMATEX supplied = reinterpret_cast<PWAVEFORMATEX>(_pDataFormat + 1);
    if (supplied->nAvgBytesPerSec != supplied->nSamplesPerSec * supplied->nBlockAlign
        || supplied->cbSize > _pDataFormat->FormatSize - minimumFormatSize)
        return STATUS_INVALID_PARAMETER;
    if (supplied->wFormatTag == WAVE_FORMAT_EXTENSIBLE
        && _pDataFormat->FormatSize < sizeof(KSDATAFORMAT_WAVEFORMATEXTENSIBLE))
        return STATUS_INVALID_PARAMETER;

    cPinFormats = GetPinSupportedDeviceFormats(_ulPin, &pPinFormats);
''')
save(name, old, s)

name = 'EndpointsCommon/MiniportStreamAudioEngineNode.cpp'
old = s = read(name)
s = one(s, '    //\n'
    '    // Miniport driver mutes/unmutes the loopback here.\n'
    '    // \n'
    '    m_ToneGenerator.SetMute(protectionOption == CONSTRICTOR_OPTION_MUTE);\n'
    '    \n'
    '    return STATUS_SUCCESS;\n', '''    // This interface is not exposed and there is no hardware loopback pin.
    UNREFERENCED_PARAMETER(protectionOption);
    return STATUS_NOT_SUPPORTED;
''')
s = one(s, '    if (m_ulNotificationIntervalMs > 0)\n',
        '    if (m_ulNotificationsPerBuffer > 0)\n')
s = one(s, '    _pPresentationPosition->u64PositionInBlocks = ullPresentationPosition * m_pWfExt->Format.nSamplesPerSec / m_pWfExt->Format.nAvgBytesPerSec;\n',
        '    _pPresentationPosition->u64PositionInBlocks = ullPresentationPosition / m_pWfExt->Format.nBlockAlign;\n')
s = one(s, '    if (_pullLinearBufferPosition)\n', '''    if (m_Timing.failed) {
        KeReleaseSpinLock(&m_PositionSpinLock, oldIrql);
        return STATUS_INTEGER_OVERFLOW;
    }
    if (_pullLinearBufferPosition)
''')
s = one(s, '    ntStatus = SetCurrentWritePositionInternal(_ulWritePosition);\n', '''    ULONGLONG target = 0;
    if (m_KsState == KSSTATE_RUN) UpdatePosition(KeQueryPerformanceCounter(NULL));
    if (m_Timing.failed) ntStatus = STATUS_INTEGER_OVERFLOW;
    else if (!m_Timing.ringTarget(_ulWritePosition, m_ulDmaBufferSize,
            m_pWfExt->Format.nBlockAlign, target)) ntStatus = STATUS_INVALID_PARAMETER;
    else ntStatus = SetCurrentWritePositionInternal(_ulWritePosition);
''')
s = one(s, '        m_bEoSReceived = TRUE;\n',
        '        m_Timing.setEos(target);\n        m_bEoSReceived = TRUE;\n')
save(name, old, s)

# These private helpers are reachable only from the unexposed hardware-engine
# interface. The pinned sample nevertheless compiles unguarded sideband calls
# here even with every sideband feature disabled. Remove that unsupported
# implementation instead of inventing a device member or enabling a feature.
name = 'EndpointsCommon/MiniportAudioEngineNode.cpp'
old = s = read(name)
for function, parameters in [
    ('GetVolumeChannelCount', ['_pulChannelCount']),
    ('GetVolumeSteppings', ['_pKsPropStepLong', '_ui32DataSize']),
    ('GetChannelVolume', ['_uiChannel', '_pVolume']),
    ('SetChannelVolume', ['_uiChannel', '_Volume']),
    ('GetPeakMeterChannelCount', ['_pulChannelCount']),
    ('GetPeakMeterSteppings', ['_pKsPropStepLong', '_ui32DataSize']),
    ('GetChannelPeakMeter', ['_uiChannel', '_plPeakMeter']),
    ('GetMuteChannelCount', ['_pulChannelCount']),
    ('GetMuteSteppings', ['_pKsPropStepLong', '_ui32DataSize']),
    ('GetChannelMute', ['_uiChannel', '_pbMute']),
    ('SetChannelMute', ['_uiChannel', '_bMute']),
]:
    s = unsupported_helper(s, function, parameters)
save(name, old, s)

name = 'common.cpp'
old = s = read(name)
s = one(s, '#include "savedata.h"\n')
s = one(s, 'PDEVICE_OBJECT          CSaveData::m_pDeviceObject = NULL;\n')
s = one(s, '    CSaveData::SetDeviceObject(DeviceObject);   //device object is needed by CSaveData\n')
save(name, old, s)

name = 'sysvad.h'
old = s = read(name)
s = one(s, 'extern DWORD g_DoNotCreateDataFiles;\n')
save(name, old, s)

name = 'adapter.cpp'
old = s = read(name)
for line in ['    PPORTCLSStreamResourceManager pPortClsResMgr        = NULL;\n',
             '    PPORTCLSStreamResourceManager2 pPortClsResMgr2      = NULL;\n']:
    s = one(s, line)
s = span(s, '        //\n        // Test: add and remove current thread as streaming audio resource.',
         '    }\n\n    SAFE_RELEASE(unknownTopology);',
         '        // AURA has no driver-owned audio thread or IRQ to register here.\n')
for line in old.splitlines(True):
    if 'g_DoNotCreateDataFiles' in line or 'g_DisableToneGenerator' in line:
        s = one(s, line)
first = '    PENDPOINT_MINIPAIR* ppAeMiniports     = g_CaptureEndpoints;'
# Replace the whole named routine body, not the shared render installer.
a = s.index('InstallAllCaptureFilters(\n')
b = s.index('\n#ifdef _USE_SingleComponentMultiFxStates', a)
routine = s[a:b]
assert first in routine
brace = routine.index('{')
s = s[:a] + routine[:brace] + '''{
    PAGED_CODE();
    UNREFERENCED_PARAMETER(_pDeviceObject);
    UNREFERENCED_PARAMETER(_pIrp);
    UNREFERENCED_PARAMETER(_pAdapterCommon);
    // AURA intentionally has no capture endpoints to install.
    return STATUS_SUCCESS;
}
''' + s[b:]
save(name, old, s)

(HERE / 'render-only.patch').write_text(''.join(patches), encoding='utf-8', newline='\n')
print(f'Wrote {len(patches)} patch lines; no upstream files changed.')
