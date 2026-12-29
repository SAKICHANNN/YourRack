"""MS-PL. Materialize pinned SysVAD files plus the fixed AURA patch.

Only reads Git objects; never edits the dependency checkout. No downloads,
installation, signing, service registration, device or audio operations.
Use --check for in-memory preparation and static contract checks only.
"""
from pathlib import Path
import argparse
import hashlib
import json
import re
import subprocess

HERE = Path(__file__).resolve().parent
WORKSPACE = HERE.parents[1]

def sha(data):
    return hashlib.sha256(data).hexdigest()

def apply_patch(originals, patch):
    """Strict unified-diff reader. No fuzzy matching, shell, or path traversal."""
    result = dict(originals)
    lines = patch.splitlines(True)
    i = 0
    while i < len(lines):
        assert lines[i].startswith('--- a/'), f'Unexpected patch line: {lines[i]}'
        oldname = lines[i][6:].strip()
        i += 1
        assert lines[i] == '+++ b/' + oldname + '\n'
        assert oldname in originals
        i += 1
        source = originals[oldname].decode('utf-8-sig').splitlines(True)
        dest = []
        cursor = 0
        while i < len(lines) and lines[i].startswith('@@'):
            match = re.fullmatch(r'@@ -(\d+),(\d+) \+(\d+),(\d+) @@\n', lines[i])
            assert match, lines[i]
            start, oldcount, newstart, newcount = map(int, match.groups())
            assert start-1 >= cursor
            dest.extend(source[cursor:start-1])
            cursor = start-1
            assert len(dest) == newstart-1
            consumed = produced = 0
            i += 1
            while i < len(lines) and not lines[i].startswith(('@@', '--- a/')):
                prefix, value = lines[i][0], lines[i][1:]
                assert prefix in ' +-'
                if prefix in ' -':
                    assert cursor < len(source) and source[cursor] == value, (oldname,cursor+1)
                    cursor += 1
                    consumed += 1
                if prefix in ' +':
                    dest.append(value)
                    produced += 1
                i += 1
            assert (consumed,produced) == (oldcount,newcount)
        dest.extend(source[cursor:])
        result[oldname] = ''.join(dest).encode()
    return result

def compact_cpp(source):
    """Ignore comments/spacing for checks of explicit initializer contracts."""
    source = re.sub(r'/\*.*?\*/|//[^\n]*', '', source, flags=re.S)
    return re.sub(r'\s+', '', source)

def array_initializer(source, type_name, name):
    match = re.search(r'static\s+' + re.escape(type_name) + r'\s+' +
                      re.escape(name) + r'\[\]\s*=\s*\{(.*?)\n\};',
                      source, flags=re.S)
    return compact_cpp(match.group(1)) if match else None

def format_contracts(topology, wave):
    """Verify the full KS declarations and retained exact-admission path.

    This is a source check, not execution of PortCls intersection, properties,
    NewStream or endpoint mix-format selection on an installed driver.
    """
    # Index zero stays 48 kHz float, without fixing a rate for either mode.
    rates = (48000, 44100, 88200, 96000, 176400, 192000)
    pairs = [(rate, subtype) for rate in rates for subtype in ('IEEE_FLOAT', 'PCM')]
    formats = []
    ranges = []
    for rate, subtype in pairs:
        subformat = 'STATICGUIDOF(KSDATAFORMAT_SUBTYPE_' + subtype + ')'
        formats.append(
            '{{sizeof(KSDATAFORMAT_WAVEFORMATEXTENSIBLE),0,0,0,'
            'STATICGUIDOF(KSDATAFORMAT_TYPE_AUDIO),' + subformat + ','
            'STATICGUIDOF(KSDATAFORMAT_SPECIFIER_WAVEFORMATEX)},'
            '{{WAVE_FORMAT_EXTENSIBLE,2,' + str(rate) + ',' + str(rate * 8) +
            ',8,32,22},32,KSAUDIO_SPEAKER_STEREO,' + subformat + '}}')
        ranges.append(
            '{{sizeof(KSDATARANGE_AUDIO),KSDATARANGE_ATTRIBUTES,0,0,'
            'STATICGUIDOF(KSDATAFORMAT_TYPE_AUDIO),' + subformat + ','
            'STATICGUIDOF(KSDATAFORMAT_SPECIFIER_WAVEFORMATEX)},2,32,32,' +
            str(rate) + ',' + str(rate) + '}')
    pointers = ['PKSDATARANGE(&AuraStreamRanges[' + str(i) + ']),'
                'PKSDATARANGE(&PinDataRangeAttributeList)' for i in range(len(pairs))]
    matcher = wave.split('CMiniportWaveRT::IsFormatSupported\n', 1)[-1].split('#ifdef SYSVAD_BTH_BYPASS', 1)[0]
    new_stream = wave.split('CMiniportWaveRT::NewStream\n', 1)[-1].split('} // NewStream', 1)[0]
    get_modes = wave.split('CMiniportWaveRT::GetModes\n', 1)[-1].split('//=============================================================================', 1)[0]
    proposal = wave.split('CMiniportWaveRT::PropertyHandlerProposedFormat\n', 1)[-1].split('} // PropertyHandlerProposedFormat', 1)[0]
    proposal_guard = ('if (kspPin->PinId >= m_pMiniportPair->WaveDescriptor->PinCount'
                      ' || kspPin->PinId >= m_DeviceFormatsAndModesCount)'
                      '{return STATUS_INVALID_PARAMETER;}')
    compact_proposal = compact_cpp(proposal)
    pin_lookup = compact_cpp('IsSystemRenderPin(kspPin->PinId)')
    modes = '{STATIC_AUDIO_SIGNALPROCESSINGMODE_DEFAULT,NULL},{STATIC_AUDIO_SIGNALPROCESSINGMODE_RAW,NULL}'
    pin_formats = ('{SystemRenderPin,AuraFormats,SIZEOF_ARRAY(AuraFormats),AuraModes,SIZEOF_ARRAY(AuraModes)},'
                   '{BridgePin,NULL,0,NULL,0}')
    properties = ('{&KSPROPSETID_Pin,KSPROPERTY_PIN_PROPOSEDATAFORMAT,'
                  'KSPROPERTY_TYPE_SET|KSPROPERTY_TYPE_BASICSUPPORT,PropertyHandler_WaveFilter}')
    # These are the production comparisons, not a Python reimplementation of
    # the matcher. A changed/removed check must fail source preparation.
    match_guards = [
        'NTSTATUS                            ntStatus = STATUS_NO_MATCH;',
        'cPinFormats = GetPinSupportedDeviceFormats(_ulPin, &pPinFormats);',
        'for (UINT iFormat = 0; iFormat < cPinFormats; iFormat++)',
        '_pDataFormat->FormatSize < minimumFormatSize',
        'supplied->nAvgBytesPerSec != supplied->nSamplesPerSec * supplied->nBlockAlign',
        'supplied->cbSize > _pDataFormat->FormatSize - minimumFormatSize',
        '_pDataFormat->FormatSize < sizeof(KSDATAFORMAT_WAVEFORMATEXTENSIBLE)',
        'pWaveFormat->wFormatTag != EXTRACT_WAVEFORMATEX_ID(&(pFormat->WaveFormatExt.SubFormat))',
        'pWaveFormat->cbSize < sizeof(WAVEFORMATEXTENSIBLE) - sizeof(WAVEFORMATEX)',
        'pWaveFormatExt->Samples.wValidBitsPerSample != pFormat->WaveFormatExt.Samples.wValidBitsPerSample',
        'pWaveFormatExt->dwChannelMask != pFormat->WaveFormatExt.dwChannelMask',
        '!IsEqualGUIDAligned(pWaveFormatExt->SubFormat, pFormat->WaveFormatExt.SubFormat)',
    ]
    match_guards += ['!IsEqualGUIDAligned(pFormat->DataFormat.' + field +
                     ', _pDataFormat->' + field + ')' for field in ('MajorFormat', 'SubFormat', 'Specifier')]
    match_guards += ['pWaveFormat->' + field + ' != pFormat->WaveFormatExt.Format.' + field
                     for field in ('nChannels', 'nSamplesPerSec', 'nBlockAlign', 'wBitsPerSample')]
    stream_gate = ['if (Capture || Pin != KSPIN_WAVE_RENDER3_SINK_SYSTEM)',
                   'ntStatus = ValidateStreamCreate(Pin, Capture);',
                   'ntStatus = IsFormatSupported(Pin, Capture, DataFormat);',
                   'stream = new (POOL_FLAG_NON_PAGED, MINWAVERT_POOLTAG)']
    modes_without_preference = (
        array_initializer(topology, 'MODE_AND_DEFAULT_FORMAT', 'AuraModes') == modes
        and array_initializer(topology, 'PIN_DEVICE_FORMATS_AND_MODES', 'AuraPinFormats') == pin_formats
        and array_initializer(topology, 'PCPROPERTY_ITEM', 'AuraWaveProperties') == properties
        and 'SignalProcessingModes[i] = modeInfo[i].Mode;' in get_modes
        and 'DefaultFormat' not in get_modes + new_stream
        and 'ntStatus = GetAttributesFromAttributeList(attributes, attributes->Size, &signalProcessingMode);' in new_stream
    )
    return {
        'exact_six_rate_stereo32_format_table': array_initializer(topology, 'KSDATAFORMAT_WAVEFORMATEXTENSIBLE', 'AuraFormats') == ','.join(formats),
        'exact_singleton_rate_ranges': array_initializer(topology, 'KSDATARANGE_AUDIO', 'AuraStreamRanges') == ','.join(ranges),
        'per_range_mode_attribute_pointers': array_initializer(topology, 'PKSDATARANGE', 'AuraStreamRangePointers') == ','.join(pointers),
        'modes_without_fixed_preferred_format_get': modes_without_preference,
        'exact_format_admission_guards_retained': all(compact_cpp(token) in compact_cpp(matcher) for token in match_guards),
        'host_format_checked_before_allocation': all(token in new_stream for token in stream_gate) and [new_stream.index(token) for token in stream_gate if token in new_stream] == sorted(new_stream.index(token) for token in stream_gate if token in new_stream),
        'proposal_pin_bounded_before_pin_kind_lookup': compact_cpp(proposal_guard) in compact_proposal
            and pin_lookup in compact_proposal
            and compact_proposal.index(compact_cpp(proposal_guard)) < compact_proposal.index(pin_lookup),
    }

def contracts(files):
    topology = files['minipairs.h'].decode()
    stream = files['EndpointsCommon/minwavertstream.cpp'].decode()
    wave = files['EndpointsCommon/minwavert.cpp'].decode()
    engine = files['EndpointsCommon/MiniportAudioEngineNode.cpp'].decode()
    combined = '\n'.join(b.decode('utf-8-sig') for p,b in files.items() if p.endswith(('.cpp','.h')))
    project = files['AURAVirtualAudio.vcxproj'].decode()
    inf = files['AURAVirtualAudio.inx'].decode()
    checks = {
        'single_endpoint_and_host': 'g_RenderEndpoints[] = { &AuraEndpoint }' in topology and 'AuraHostInstances = 1' in topology,
        'capture_endpoint_count_zero': '#define g_cCaptureEndpoints 0' in topology,
        'two_wave_pins_compile_assertion': 'SIZEOF_ARRAY(AuraWavePins)==2 && SIZEOF_ARRAY(AuraPinFormats)==2' in topology,
        'direct_wave_connection': '{PCFILTER_NODE,AuraHost,PCFILTER_NODE,AuraWaveBridge}' in topology,
        'direct_topology_connection': '{PCFILTER_NODE,AuraTopoBridge,PCFILTER_NODE,AuraTerminal}' in topology,
        'no_hardware_nodes': 'AuraWaveNodeCount = 0' in topology and 'AuraTopoNodeCount = 0' in topology,
        'no_unsupported_endpoint_descriptors': not any(t in topology for t in ['OffloadRenderPin','RenderLoopbackPin','KSNODETYPE_AUDIO_ENGINE','KSNODETYPE_SUM','KSNODETYPE_VOLUME','KSNODETYPE_MUTE','KSNODETYPE_PEAKMETER','ENDPOINT_OFFLOAD_SUPPORTED','ENDPOINT_LOOPBACK_SUPPORTED','KSCATEGORY_CAPTURE']),
        'no_save_or_tone_code': not any(t in combined for t in ['m_SaveData','m_ToneGenerator','GenerateSine','CSaveData::','#include "savedata.h"','#include "tonegenerator.h"']),
        'capture_and_bridge_streams_rejected': 'if (Capture || Pin != KSPIN_WAVE_RENDER3_SINK_SYSTEM)' in wave,
        'no_stream_hw_engine_query': not any(t in stream for t in ['Interface, IID_IMiniportStreamAudioEngineNode)','Interface, IID_IMiniportStreamAudioEngineNode2)']),
        'no_sideband_or_fake_device_controls': 'm_pSidebandDevice' not in engine and engine.count('// AURA has no hardware volume, mute or peak meter.') == 11,
        'no_install_thread_resource_self_test': not any(t in files['adapter.cpp'].decode() for t in ['pPortClsResMgr', 'PsGetCurrentThread()', 'AddStreamResource', 'RemoveStreamResource']),
        'wavert_timing_retained': all(t in stream for t in ['TimerNotifyRT','KeSetEvent','m_Timing.advance(','m_Timing.presentationFrames','m_Timing.linearFrames','m_Timing.packets(', 'm_Timing.packetsPending(', 'AllocatePagesForMdl','m_bEoSReceived']),
        'frame_aligned_packet_allocation': 'aura_driver::bufferContract(RequestedSize_, NotificationCount_' in stream,
        'shared_integer_clock_helper': 'VirtualTiming.h' in files and '#include "VirtualTiming.h"' in files['EndpointsCommon/minwavertstream.h'].decode(),
        'no_integer_millisecond_notification': 'm_ulNotificationIntervalMs' not in combined and 'TimeElapsedInMS' not in stream,
        'absolute_eos_packet_epoch': all(t in stream for t in ['m_Timing.expectedPacket(', 'm_Timing.packetTarget(', 'm_Timing.setEos(target)']),
        'terminal_notification_survives_pause_queries': all(t in stream for t in ['m_ulNotificationsPerBuffer && m_Timing.needsTimer()', 'm_Timing.terminalPending()', 'm_Timing.commitNotifications(']) and stream.index('KeSetEvent(nleCurrent->NotificationEvent') < stream.index('m_Timing.commitNotifications('),
        'terminal_callback_no_event_is_bounded': 'if (!_this->m_Timing.rearmAfterCallback()) ExCancelTimer(' in stream,
        'stop_resets_clock_and_carries': all(t in stream for t in ['m_Timing.stop();', 'm_hnsElapsedTimeCarryForward = m_hnsDPCTimeCarryForward = 0;', 'm_byteDisplacementCarryForward = 0;']),
        'one_shot_frame_boundary_timer': all(t in stream for t in ['m_Timing.nextDelayFrom(', '-static_cast<LONGLONG>(delayHns), 0, NULL)']),
        'own_hardware_id': 'Root\\AURA_VIRTUAL_AUDIO' in inf and 'Root\\sysvad' not in inf,
        'no_capture_or_apo_inf': not any(t in inf for t in ['KSCATEGORY_CAPTURE','HKCR','FX\\','SoundID']),
        'isolated_unsigned_build': '<SignMode>Off</SignMode>' in project and not any(t in project for t in ['SYSVAD_BTH_BYPASS;','SYSVAD_USB_SIDEBAND;','SYSVAD_A2DP_SIDEBAND;','savedata.cpp','tonegenerator.cpp','JUCE','ProjectReference']),
    }
    checks.update(format_contracts(topology, wave))
    for name, passed in checks.items():
        if not passed:
            raise RuntimeError('Static contract failed: '+name)
    return checks

def main():
    parser = argparse.ArgumentParser(description=__doc__)
    parser.add_argument('--source', type=Path, default=WORKSPACE/'.deps/windows-driver-samples')
    parser.add_argument('--output', type=Path, default=WORKSPACE/'artifacts/driver-source')
    parser.add_argument('--check', action='store_true')
    args = parser.parse_args()
    manifest = json.loads((HERE/'upstream.json').read_text())
    files = {}
    for item in manifest['files']:
        data = subprocess.check_output(['git','-C',str(args.source),'show',manifest['commit']+':audio/sysvad/'+item['path']])
        if sha(data) != item['sha256']:
            raise RuntimeError('Upstream hash mismatch: '+item['path'])
        files[item['path']] = data
    patch = (HERE/'render-only.patch').read_bytes()
    files = apply_patch(files, patch.decode())
    for path in sorted((HERE/'overlay').iterdir()):
        assert path.is_file()
        files[path.name] = path.read_bytes()
    files['LICENSE'] = (HERE/'LICENSE').read_bytes()
    checks = contracts(files)
    report = {'upstreamCommit':manifest['commit'],'patchSha256':sha(patch),
              'staticChecks':checks,'compiled':False,'installed':False,'audioVerified':False,
              'files':{name:sha(data) for name,data in sorted(files.items())}}
    if not args.check:
        output = args.output.resolve()
        artifacts = (WORKSPACE/'artifacts').resolve()
        if not output.is_relative_to(artifacts) or output == artifacts:
            raise RuntimeError('Output must be a child of this workspace artifacts directory')
        if output.exists() and any(output.iterdir()):
            raise RuntimeError('Refusing to overwrite nonempty output; choose a new --output directory')
        for name,data in files.items():
            target = output/name
            target.parent.mkdir(parents=True,exist_ok=True)
            target.write_bytes(data)
        (output/'source-manifest.json').write_text(json.dumps(report,indent=2)+'\n')
        print(str(output/'AURAVirtualAudio.vcxproj'))
    print(json.dumps({'upstreamCommit':manifest['commit'],'staticChecksPassed':len(checks),
                      'sourceFiles':len(files),'checkOnly':args.check}))

if __name__ == '__main__':
    main()
