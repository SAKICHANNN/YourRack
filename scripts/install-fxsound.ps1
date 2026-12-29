# Fixed optional external ingress; default is read-only preparation.
# Never elevates, retries installation, removes devices, changes security or reboots.
# After Apply, restores only install-owned ordinary output changes to the baseline.
# Fresh read/set pairs are not atomic; concurrent user changes in that gap cannot
# be excluded. Late endpoint/default notifications still need target qualification.
param(
    [Parameter(Mandatory=$true)][string]$PreparedDirectory,
    [Parameter(Mandatory=$true)][string]$RootBinder,
    [Parameter(Mandatory=$true)][ValidatePattern('^[0-9a-fA-F]{64}$')][string]$RootBinderSha256,
    [Parameter(Mandatory=$true)][string]$OutputDirectory,
    [switch]$Apply,
    [string]$ApprovedComputer = '', [int]$ApprovedBuild = 0,
    [string]$ApprovalReference = '', [string]$RecoveryReference = '', [string]$TargetPolicyReference = '',
    [string]$TransactionRoot = ''
)
$ErrorActionPreference = 'Stop'
$root = Split-Path -Parent $PSScriptRoot
. (Join-Path $PSScriptRoot 'driver-install-identities.ps1')
. (Join-Path $PSScriptRoot 'driver-default-recovery.ps1')
. (Join-Path $PSScriptRoot 'driver-transaction-paths.ps1')
$transactionRootPath = Get-AuraTransactionRoot -TransactionRoot $TransactionRoot -WorkspaceRoot $root
function Regular-Path([string]$Path, [bool]$Directory) {
    $item = Get-Item -LiteralPath $Path -Force
    if ($item.PSIsContainer -ne $Directory) { throw 'Wrong path kind.' }
    for ($p=$item.FullName; $p; $p=[IO.Path]::GetDirectoryName($p)) {
        if ((Get-Item -LiteralPath $p -Force).Attributes -band [IO.FileAttributes]::ReparsePoint) { throw 'Reparse ancestry is unsupported.' }
    }
    return $item.FullName
}
$bundle = Regular-Path $PreparedDirectory $true
$binder = Regular-Path $RootBinder $false
$out = Get-AuraFreshTransactionOutput -OutputDirectory $OutputDirectory -TransactionRoot $transactionRootPath
$null = Regular-Path ([IO.Path]::GetDirectoryName($out)) $true
if ($Apply) {
    if ($ApprovedComputer -cne [Environment]::MachineName -or $ApprovedBuild -lt 19041 -or
        [string]::IsNullOrWhiteSpace($ApprovalReference) -or [string]::IsNullOrWhiteSpace($RecoveryReference) -or
        [string]::IsNullOrWhiteSpace($TargetPolicyReference)) { throw 'Apply requires separate exact-computer/build approval and recovery/target-policy references.' }
    $actual = Get-ItemProperty -LiteralPath 'HKLM:\SOFTWARE\Microsoft\Windows NT\CurrentVersion'
    if ([int]$actual.CurrentBuildNumber -ne $ApprovedBuild -or ![Environment]::Is64BitProcess -or [Runtime.InteropServices.RuntimeInformation]::OSArchitecture.ToString() -ne 'X64') { throw 'Unapproved target architecture/build or 32-bit installer process.' }
    $principal = New-Object Security.Principal.WindowsPrincipal([Security.Principal.WindowsIdentity]::GetCurrent())
    if (!$principal.IsInRole([Security.Principal.WindowsBuiltInRole]::Administrator)) { throw 'Already elevated administrator required; no UAC/elevation is requested.' }
}
$locks = @(); $mutex = $null; $mutexOwned = $false; $phaseNumber = 0
$beforeEndpoints=$null; $defaultRecoveryEntered=$false; $defaultRecoveryAttempt=0; $defaultQueryIndex=0
$journal = [ordered]@{computer=[Environment]::MachineName;applyRequested=[bool]$Apply;phase='started';
    approvalReference=$ApprovalReference;recoveryReference=$RecoveryReference;targetPolicyReference=$TargetPolicyReference;
    commandsAttempted=@();commandsCompleted=@();createdInstanceId=$null;publishedInf=$null;
    bindingVerified=$false;audioVerified=$false;rollbackVerified=$false;deploymentReady=$false;rebootRequired=$false;error=$null;
    defaultsRestorationAttempted=$false;defaultsRestored=$false;defaultsMatchBaseline=$false;defaultRestorationActions=@()}
$journal.defaultRestorationAtomic=$false
function Save-Phase {
    $file = [IO.File]::Open((Join-Path $out ('phase-' + $script:phaseNumber.ToString('D2') + '.json')),[IO.FileMode]::CreateNew,[IO.FileAccess]::Write,[IO.FileShare]::None)
    try { $bytes=[Text.Encoding]::UTF8.GetBytes(($journal | ConvertTo-Json -Depth 12));$file.Write($bytes,0,$bytes.Length);$file.Flush($true) } finally { $file.Dispose() }
    $script:phaseNumber++
}
function Fx-State {
    $nodes=@();$packages=@()
    foreach ($node in @(Get-PnpDevice | Where-Object { $_.InstanceId.StartsWith('ROOT\',[StringComparison]::OrdinalIgnoreCase) })) {
        $ids=@((Get-PnpDeviceProperty -InstanceId $node.InstanceId -KeyName 'DEVPKEY_Device_HardwareIds').Data)
        if ($ids -icontains 'Root\FXVAD' -or $ids -icontains '*FXVAD') { $nodes += @{instanceId=$node.InstanceId;hardwareIds=$ids} }
    }
    foreach ($file in @(Get-ChildItem -LiteralPath (Join-Path $env:windir 'INF') -Filter 'oem*.inf' -File)) {
        if ($file.Length -gt 8MB -or ($file.Attributes -band [IO.FileAttributes]::ReparsePoint)) { throw 'Incomplete bounded OEM inventory.' }
        if ((Get-Content -LiteralPath $file.FullName -Raw).IndexOf('FXVAD',[StringComparison]::OrdinalIgnoreCase) -ge 0) { $packages += @{name=$file.Name;sha256=(Get-FileHash -LiteralPath $file.FullName).Hash} }
    }
    $service = Test-Path -LiteralPath 'Registry::HKEY_LOCAL_MACHINE\SYSTEM\CurrentControlSet\Services\FXVAD' -ErrorAction Stop
    return @{nodes=$nodes;packages=$packages;servicePresent=$service}
}
function Native-Action([string]$Tool, [string[]]$Arguments, [string]$Phase) {
    $journal.phase=$Phase + '-pending';$journal.commandsAttempted+=@{tool=$Tool;arguments=$Arguments};Save-Phase
    $previousPreference=$ErrorActionPreference
    try {
        $ErrorActionPreference='Continue';$global:LASTEXITCODE=$null
        & $Tool @Arguments *> (Join-Path $out ($Phase + '.log'))
        $code=$LASTEXITCODE
    } finally { $ErrorActionPreference=$previousPreference }
    if ($null -eq $code) { throw "Native step $Phase has no returned exit code; outcome is unconfirmed." }
    if ($code -eq 3010) { $journal.rebootRequired=$true }
    $journal.commandsCompleted+=@{name=$Phase;tool=$Tool;arguments=$Arguments;exit=$code;exitCode=$code};$journal.phase=$Phase + '-returned';Save-Phase
    if ($code -eq 3010) { throw "Native step $Phase requires reboot; stop without verified-binding claim or automatic reboot." }
    if ($code -ne 0) { throw "Native step $Phase returned $code; stop without retry, removal or reboot." }
}
function Endpoints([string]$Name) {
    $path=Join-Path $out $Name
    & (Join-Path $stage 'payload/AuraWasapiInspect.exe') $path *> (Join-Path $out ($Name + '.log'))
    if ($LASTEXITCODE -ne 0) { throw 'Endpoint/default observation failed.' }
    $data=Get-Content -LiteralPath $path -Raw -Encoding utf8 | ConvertFrom-Json
    Assert-AuraDefaultRoleSnapshot $data
    return $data
}
function Initialize-AuraInstallDefaultNative {
    if ('Aura.InstallDefaultNativeV912' -as [type]) { return }
    Add-Type -TypeDefinition @'
using System;
using System.Runtime.InteropServices;
namespace Aura {
 [StructLayout(LayoutKind.Sequential)] struct InstallKey { public Guid format; public uint id; }
 [StructLayout(LayoutKind.Explicit, Size=24)] struct InstallVariant {
  [FieldOffset(0)] public ushort type; [FieldOffset(8)] public IntPtr value;
 }
 [ComImport, Guid("BCDE0395-E52F-467C-8E3D-C4579291692E")] class InstallEnumerator {}
 [ComImport, Guid("A95664D2-9614-4F35-A746-DE8DB63617E6"), InterfaceType(ComInterfaceType.InterfaceIsIUnknown)]
 interface InstallEnumeration {
  [PreserveSig] int EnumAudioEndpoints(int flow,uint mask,out IntPtr devices);
  [PreserveSig] int GetDefaultAudioEndpoint(int flow,int role,out InstallDevice device);
  [PreserveSig] int GetDevice([MarshalAs(UnmanagedType.LPWStr)] string id,out InstallDevice device);
 }
 [ComImport, Guid("D666063F-1587-4E43-81F1-B948E807363F"), InterfaceType(ComInterfaceType.InterfaceIsIUnknown)]
 interface InstallDevice {
  [PreserveSig] int Activate(ref Guid iid,uint context,IntPtr activation,out IntPtr result);
  [PreserveSig] int OpenPropertyStore(uint access,out InstallProperties properties);
  [PreserveSig] int GetId(out IntPtr id);
  [PreserveSig] int GetState(out uint state);
 }
 [ComImport, Guid("886D8EEB-8CF2-4446-8D02-CDBA1DBDCF99"), InterfaceType(ComInterfaceType.InterfaceIsIUnknown)]
 interface InstallProperties {
  [PreserveSig] int GetCount(out uint count);
  [PreserveSig] int GetAt(uint index,out InstallKey key);
  [PreserveSig] int GetValue(ref InstallKey key,out InstallVariant value);
 }
 [ComImport, Guid("870AF99C-171D-4F9E-AF0D-E63DF40C2BC9")] class InstallPolicyClient {}
 [ComImport, Guid("F8679F50-850A-41CF-9C72-430F290290C8"), InterfaceType(ComInterfaceType.InterfaceIsIUnknown)]
 interface InstallPolicy {
  [PreserveSig] int GetMixFormat(); [PreserveSig] int GetDeviceFormat();
  [PreserveSig] int ResetDeviceFormat(); [PreserveSig] int SetDeviceFormat();
  [PreserveSig] int GetProcessingPeriod(); [PreserveSig] int SetProcessingPeriod();
  [PreserveSig] int GetShareMode(); [PreserveSig] int SetShareMode();
  [PreserveSig] int GetPropertyValue(); [PreserveSig] int SetPropertyValue();
  [PreserveSig] int SetDefaultEndpoint([MarshalAs(UnmanagedType.LPWStr)] string id,int role);
 }
 public sealed class InstallFilterIdentity {
  public string deviceId,instanceId=""; public int hresult,variantType; public bool readOnly=true;
 }
 public static class InstallDefaultNativeV912 {
  [DllImport("ole32.dll")] static extern int PropVariantClear(ref InstallVariant value);
  public static void CheckPolicyAvailable() {
   object policy=new InstallPolicyClient();
   try { if(!(((object)policy) is InstallPolicy))throw new InvalidOperationException("Default policy interface unavailable."); }
   finally {Marshal.FinalReleaseComObject(policy);}
  }
  public static InstallFilterIdentity ReadFilterIdentity(string id) {
   var result=new InstallFilterIdentity();result.deviceId=id;
   object enumerator=null;InstallDevice device=null;InstallProperties properties=null;
   InstallVariant value=new InstallVariant();
   try {
    if(String.IsNullOrWhiteSpace(id)||id.Length>32767)throw new ArgumentException("Exact filter device ID required.");
    enumerator=new InstallEnumerator();
    result.hresult=((InstallEnumeration)enumerator).GetDevice(id,out device);
    if(result.hresult!=0||device==null)return result;
    result.hresult=device.OpenPropertyStore(0,out properties);
    if(result.hresult!=0||properties==null)return result;
    var key=new InstallKey();key.format=new Guid("78C34FC8-104A-4ACA-9EA4-524D52996E57");key.id=256;
    result.hresult=properties.GetValue(ref key,out value);result.variantType=value.type;
    if(result.hresult==0&&value.type==31&&value.value!=IntPtr.Zero)result.instanceId=Marshal.PtrToStringUni(value.value);
   } catch(Exception error) { result.hresult=Marshal.GetHRForException(error); }
   finally {
    PropVariantClear(ref value);
    if(properties!=null)Marshal.FinalReleaseComObject(properties);
    if(device!=null)Marshal.FinalReleaseComObject(device);
    if(enumerator!=null)Marshal.FinalReleaseComObject(enumerator);
   }
   return result;
  }
  public static int RestoreOrdinary(string id,int role) {
   if((role!=0&&role!=1)||String.IsNullOrWhiteSpace(id)||id.Length>1024||id.IndexOf('\0')>=0)
    throw new ArgumentException("Only an exact existing ordinary render endpoint may be restored.");
   object policy=new InstallPolicyClient();
   try {return ((InstallPolicy)policy).SetDefaultEndpoint(id,role);}
   finally {Marshal.FinalReleaseComObject(policy);}
  }
 }
}
'@
}
function Install-ReadOnlyReport([string[]]$Arguments, [string]$Name) {
    $path=Join-Path $out $Name
    & (Join-Path $stage 'payload/AuraWasapiInspect.exe') @Arguments $path *> ($path+'.log')
    if ($LASTEXITCODE -ne 0) { throw 'Installation endpoint ownership observation failed.' }
    return (Get-Content -LiteralPath $path -Raw -Encoding utf8 | ConvertFrom-Json)
}
function Restore-InstallDefaults {
    if (!$Apply -or $null -eq $beforeEndpoints -or !$journal.createdInstanceId -or $script:defaultRecoveryEntered) { return }
    $script:defaultRecoveryEntered=$true
    $attempt=$script:defaultRecoveryAttempt; $script:defaultRecoveryAttempt++
    $prefix='default-recovery-'+$attempt.ToString('D2')+'-'
    $journal.defaultsRestorationAttempted=$true; Save-Phase
    # The recorded creation identity, not a similarly named device, owns recovery.
    $owned=$journal.createdInstanceId
    $hardware=@((Get-PnpDeviceProperty -InstanceId $owned -KeyName DEVPKEY_Device_HardwareIds).Data)
    if ($hardware.Count -ne 1 -or $hardware[0] -ine 'Root\FXVAD') { throw 'Recorded installation node no longer matches its exact hardware identity.' }
    $after=Endpoints ($prefix+'post-install.json')
    $interfaces=Install-ReadOnlyReport @('--interfaces',$owned) ($prefix+'interfaces.json')
    $topologies=@{}
    foreach ($endpoint in @($after.endpoints | Where-Object { $_.flow -ceq 'render' })) {
        if (@($beforeEndpoints.endpoints | Where-Object { $_.id -ceq $endpoint.id }).Count) { continue }
        $topology=Install-ReadOnlyReport @('--topology',$endpoint.id) ($prefix+'topology-'+$topologies.Count+'.json')
        foreach ($connector in @($topology.connectors)) {
            if ($connector.connected.value -eq $true -and $connector.connectedDeviceId.hresult -eq 0) {
                Initialize-AuraInstallDefaultNative
                $identity=[Aura.InstallDefaultNativeV912]::ReadFilterIdentity([string]$connector.connectedDeviceId.value)
                $connector | Add-Member -NotePropertyName connectedInstance -NotePropertyValue $identity
            }
        }
        $proof=Join-Path $out ($prefix+'ownership-'+$topologies.Count+'.json')
        $proofFile=[IO.File]::Open($proof,[IO.FileMode]::CreateNew,[IO.FileAccess]::Write,[IO.FileShare]::Read)
        try { $bytes=[Text.Encoding]::UTF8.GetBytes(($topology | ConvertTo-Json -Depth 24)); $proofFile.Write($bytes,0,$bytes.Length); $proofFile.Flush($true) }
        finally { $proofFile.Dispose() }
        $topologies[$endpoint.id]=$topology
    }
    $ids=@(Get-AuraInstallOwnedRenderIds -Before $beforeEndpoints -After $after -InstanceId $owned -Interfaces $interfaces -Topologies $topologies)
    $query={ $name=$prefix+'query-'+$script:defaultQueryIndex.ToString('D3')+'.json'; $script:defaultQueryIndex++; Endpoints $name }
    $record={ param($entry) $journal.defaultRestorationActions+=@($entry); Save-Phase }
    $applyRole={
        param($role,$id)
        $liveHardware=@((Get-PnpDeviceProperty -InstanceId $owned -KeyName DEVPKEY_Device_HardwareIds).Data)
        if ($liveHardware.Count -ne 1 -or $liveHardware[0] -ine 'Root\FXVAD') { throw 'Owned installation node changed before output restoration.' }
        Initialize-AuraInstallDefaultNative
        [Aura.InstallDefaultNativeV912]::RestoreOrdinary($id,[int]$role)
    }
    $result=Restore-AuraInstallDefaultRoles -Before $beforeEndpoints -OwnedRenderIds $ids -Query $query -Apply $applyRole -Record $record
    $journal.defaultsRestored=$result.restored; $journal.defaultsMatchBaseline=$result.restored
    $journal.defaultRestorationReason=$result.reason; Save-Phase
    if (!$result.restored) { throw ('Original Windows outputs not restored: '+$result.reason) }
}
try {
    $locks += [IO.File]::Open($binder,[IO.FileMode]::Open,[IO.FileAccess]::Read,[IO.FileShare]::Read)
    if ((Get-FileHash -LiteralPath $binder).Hash -ine $RootBinderSha256) { throw 'Reviewed binder bytes changed.' }
    New-Item -ItemType Directory -Path $out | Out-Null
    $locks += [IO.File]::Open((Join-Path $out 'install-owner.lock'),[IO.FileMode]::CreateNew,[IO.FileAccess]::ReadWrite,[IO.FileShare]::None)
    Save-Phase
    # Fixed reviewed helper versions, not helper hashes supplied by mutable bundle metadata.
    $stage=Join-Path $out 'prepared'
    $runtimeExpected=@{
        'msvcp140.dll'='0f885b509a685d2bbfa652fed26b5fb31d88fbdab0a978c641d1c7b8aa460aa9'
        'vcruntime140.dll'='d5e4d9a3e835fa679450145d6a7d94e36573a509317111904d9b3712c30d9066'
        'vcruntime140_1.dll'='1f2d41c4aa5db0bc33ebf7b66d72943a817d7ce6cbe880502a9403823633093f'
    }
    $runtimeCount=@($runtimeExpected.Keys | Where-Object { Test-Path -LiteralPath (Join-Path $bundle ('payload/'+$_)) }).Count
    if ($runtimeCount -ne 0 -and $runtimeCount -ne $runtimeExpected.Count) { throw 'Incomplete private runtime set.' }
    $runtimeSource=if ($runtimeCount) { Join-Path $bundle 'payload' } else { '' }
    $usageSource=Join-Path $bundle 'payload/AuraDriverUsageInspect.exe'
    $hasUsageInspector=Test-Path -LiteralPath $usageSource
    if (!$hasUsageInspector) { $usageSource='' }
    & (Join-Path $PSScriptRoot 'prepare-fxsound-deployment.ps1') -DriverDirectory (Join-Path $bundle 'payload') `
        -RootCreator (Join-Path $bundle 'payload/AuraRootDeviceTool.exe') -EndpointInspector (Join-Path $bundle 'payload/AuraWasapiInspect.exe') `
        -TrustInspector (Join-Path $bundle 'payload/AuraFxPackageInspect.exe') -OutputDirectory $stage `
        -RootCreatorSha256 c77a0e5eaf8547e85ca7e3a6a88a3ea6cb479b2a5c1258198abcf0e0790d5aad `
        -EndpointInspectorSha256 ef2a1119024058cb73c83d961e1869edeb257987e7f0e8fbec285a8ac17a9fbc `
        -TrustInspectorSha256 af72b804489bed985778af0e1fa867db53f1814bddab46618c097c0fb7097307 -RuntimeDirectory $runtimeSource -UsageInspector $usageSource -TransactionRoot $transactionRootPath
    $review=Get-Content -LiteralPath (Join-Path $stage 'review.json') -Raw -Encoding utf8 | ConvertFrom-Json
    $journal.windowsDriverTrustPassedOnPreparationHost=$review.windowsDriverTrustProviderPassedOnPreparationHost
    $journal.firstInstallEligible=$review.firstInstallEligible
    $journal.privateRuntimeStaged=$review.privateRuntimeStaged
    $journal.ambientVcRuntimeRequired=$review.ambientVcRuntimeRequired
    $journal.rollbackUsageInspectorStaged=$review.rollbackUsageInspectorStaged
    $inf=Join-Path $stage 'payload/fxvad.inf'
    if ($inf.Length -ge 260) { throw 'Native binder requires INF path shorter than MAX_PATH.' }
    $expected=@{
        'fxvad.inf'='ba175cfddd91b87bdda3f1df2a70249e1742e846b843381eb0438b70f91a110a'
        'fxvad.sys'='425629b6309000013e8cd1a9b827bee365d21c9f743873aadd0c3bc96a999d2a'
        'fxvadntamd64.cat'='25c8dae186155d20f74feedefb4f84161e4215925b8fd0c898f68f3e50ebcd7d'
        'AuraRootDeviceTool.exe'='c77a0e5eaf8547e85ca7e3a6a88a3ea6cb479b2a5c1258198abcf0e0790d5aad'
        'AuraWasapiInspect.exe'='ef2a1119024058cb73c83d961e1869edeb257987e7f0e8fbec285a8ac17a9fbc'
        'AuraFxPackageInspect.exe'='af72b804489bed985778af0e1fa867db53f1814bddab46618c097c0fb7097307'
    }
    if ($runtimeCount) { foreach ($name in $runtimeExpected.Keys) { $expected[$name]=$runtimeExpected[$name] } }
    if ($hasUsageInspector) { $expected['AuraDriverUsageInspect.exe']='ba7dfa29fa74850397620343baa928ef1f223599af9edd649fd8ccea6de339b6' }
    $payloadFiles=@(Get-ChildItem -LiteralPath (Join-Path $stage 'payload') -File)
    if ($payloadFiles.Count -ne $expected.Count) { throw 'Unexpected staged payload count.' }
    foreach ($file in $payloadFiles) {
        $null=Regular-Path $file.FullName $false
        $locks += [IO.File]::Open($file.FullName,[IO.FileMode]::Open,[IO.FileAccess]::Read,[IO.FileShare]::Read)
        if (!$expected.ContainsKey($file.Name) -or (Get-FileHash -LiteralPath $file.FullName).Hash -ine $expected[$file.Name]) { throw 'Staged reviewed bytes changed after preparation.' }
    }
    $boundTool=Join-Path $out 'AuraDriverBindTool.exe';Copy-Item -LiteralPath $binder -Destination $boundTool
    $locks += [IO.File]::Open($boundTool,[IO.FileMode]::Open,[IO.FileAccess]::Read,[IO.FileShare]::Read)
    if ((Get-FileHash -LiteralPath $boundTool).Hash -ine $RootBinderSha256) { throw 'Staged binder bytes changed.' }
    if ($runtimeCount) {
        foreach ($name in $runtimeExpected.Keys) {
            $runtimeDestination=Join-Path $out $name
            Copy-Item -LiteralPath (Join-Path $stage ('payload/'+$name)) -Destination $runtimeDestination
            $locks += [IO.File]::Open($runtimeDestination,[IO.FileMode]::Open,[IO.FileAccess]::Read,[IO.FileShare]::Read)
            if ((Get-FileHash -LiteralPath $runtimeDestination).Hash -ine $runtimeExpected[$name]) { throw 'Staged binder runtime bytes changed.' }
        }
    }
    $journal.phase='prepared';Save-Phase
    if (!$Apply) { Write-Output 'Preparation complete; no installation attempted. Existing ingress is preserved.';return }
    if ($review.firstInstallEligible -ne $true) { throw 'Existing FXVAD node/package/service: refuse first-install; never remove them to proceed.' }
    $mutex=New-Object Threading.Mutex($false,'Global\AURA.FxSoundInstall')
    try { $mutexOwned=$mutex.WaitOne(0) } catch [Threading.AbandonedMutexException] { $mutexOwned=$true;throw 'Abandoned installer: inspect original transaction before any new action.' }
    if (!$mutexOwned) { throw 'Another FxSound installer holds the lifetime mutex.' }
    $before=Fx-State
    if ($before.nodes.Count -or $before.packages.Count -or $before.servicePresent) { throw 'Fresh first-install inventory is no longer empty.' }
    $before | ConvertTo-Json -Depth 6 | Set-Content -LiteralPath (Join-Path $out 'inventory-before.json') -Encoding utf8
    $journal.fxBeforeInventorySha256=(Get-FileHash -LiteralPath (Join-Path $out 'inventory-before.json')).Hash
    . (Join-Path $PSScriptRoot 'driver-store-inventory.ps1')
    $storeBefore=Join-Path $out 'before';New-Item -ItemType Directory -Path $storeBefore | Out-Null
    $store=Get-AuraDriverStoreInventory -Directory $storeBefore
    if (!$store.complete) { throw 'Complete before driver-store inventory required for exact recovery.' }
    $store | ConvertTo-Json -Depth 10 | Set-Content -LiteralPath (Join-Path $storeBefore 'summary.json') -Encoding utf8
    $journal.beforeInventorySha256=(Get-FileHash -LiteralPath (Join-Path $storeBefore 'summary.json')).Hash
    $journal.fxFirstInstallAbsent=$true
    $journal.files=@($expected.Keys | Where-Object { $_ -in @('fxvad.inf','fxvad.sys','fxvadntamd64.cat') } | ForEach-Object { @{name=$_;sha256=$expected[$_]} })
    $journal.phase='before-store-confirmed';Save-Phase
    # Fail compilation, language-mode or COM availability before creating any
    # device; never first discover a missing recovery dependency after binding.
    Initialize-AuraInstallDefaultNative
    [Aura.InstallDefaultNativeV912]::CheckPolicyAvailable()
    $beforeEndpoints=Endpoints 'endpoints-immediate-before.json'
    # Persistent bundle-local intent stops automatic reuse after a parent/orphan interruption.
    $claim=[IO.File]::Open((Join-Path $bundle 'install-apply.claim'),[IO.FileMode]::CreateNew,[IO.FileAccess]::Write,[IO.FileShare]::None)
    try { $bytes=[Text.Encoding]::UTF8.GetBytes($out);$claim.Write($bytes,0,$bytes.Length);$claim.Flush($true) } finally { $claim.Dispose() }
    $receipt=Join-Path $out 'created-node.jsonl'
    Native-Action (Join-Path $stage 'payload/AuraRootDeviceTool.exe') @('--create-fxsound','--approved-install',$receipt) 'create-node'
    $id=Read-AuraCreatedInstance -ReceiptPath $receipt -Profile fxsound
    $journal.createdInstanceId=$id;$journal.phase='created-identity';Save-Phase
    $fresh=Fx-State
    if ($fresh.nodes.Count -ne 1 -or $fresh.nodes[0].instanceId -ine $id -or $fresh.packages.Count -or $fresh.servicePresent) { throw 'Concurrent/bound state changed; stop before staging.' }
    Native-Action (Join-Path $env:windir 'System32/pnputil.exe') @('/add-driver',$inf) 'stage-package'
    $staged=Fx-State
    if ($staged.nodes.Count -ne 1 -or $staged.nodes[0].instanceId -ine $id -or $staged.packages.Count -ne 1 -or
        $staged.packages[0].sha256 -ine (Get-FileHash -LiteralPath $inf).Hash) { throw 'Staged package identity is ambiguous.' }
    $journal.stagedPublishedInf=$staged.packages[0].name;$journal.phase='staged-identity';Save-Phase
    $storeAfter=Join-Path $out 'after-stage';New-Item -ItemType Directory -Path $storeAfter | Out-Null
    $afterStore=Get-AuraDriverStoreInventory -Directory $storeAfter -KnownPublishedNames @($journal.stagedPublishedInf)
    $afterStore | ConvertTo-Json -Depth 10 | Set-Content -LiteralPath (Join-Path $storeAfter 'summary.json') -Encoding utf8
    $journal.afterInventoryComplete=$afterStore.complete
    $journal.newPackageCandidates=@($afterStore.candidates | Where-Object { $_.publishedInf -ieq $journal.stagedPublishedInf -and @($store.publishedInfHashes.name) -inotcontains $_.publishedInf })
    $journal.phase='stage-store-observed';Save-Phase
    if (!$afterStore.complete -or $journal.newPackageCandidates.Count -ne 1) { throw 'No uniquely new recorded OEM package; stop before binding.' }
    Native-Action $boundTool @('--bind-fxsound','--approved-install',$id,$inf,(Join-Path $out 'bound-node.jsonl')) 'bind-node'
    $node=@{instanceId=$id}
    foreach ($pair in @(@('hardwareIds','HardwareIds'),@('publishedInf','DriverInfPath'),@('driverVersion','DriverVersion'),@('service','Service'),@('problemCode','ProblemCode'),@('present','IsPresent'))) {
        $node[$pair[0]]=(Get-PnpDeviceProperty -InstanceId $id -KeyName ('DEVPKEY_Device_'+$pair[1])).Data
    }
    $journal.observedNode=$node;Save-Phase
    if (@($node.hardwareIds).Count -ne 1 -or $node.hardwareIds[0] -ine 'Root\FXVAD' -or $node.present -ne $true -or
        $node.problemCode -ne 0 -or $node.service -ine 'FXVAD' -or $node.driverVersion -cne '14.1.0.0' -or
        $node.publishedInf -notmatch '^oem[0-9]+\.inf$' -or $node.publishedInf -ine $journal.stagedPublishedInf -or
        (Get-FileHash -LiteralPath (Join-Path $env:windir ('INF/'+$node.publishedInf))).Hash -ine (Get-FileHash -LiteralPath $inf).Hash -or
        (Get-FileHash -LiteralPath (Join-Path $env:windir 'System32/drivers/fxvad.sys')).Hash -ine '425629b6309000013e8cd1a9b827bee365d21c9f743873aadd0c3bc96a999d2a') { throw 'Expected node/package/service/SYS binding not confirmed.' }
    if ((Get-Service -Name FXVAD).Status -ne 'Running') { throw 'FXVAD service is not running.' }
    $journal.publishedInf=$node.publishedInf;$journal.bindingVerified=$true
    $afterEndpoints=Endpoints 'endpoints-after.json'
    $changes=@()
    foreach ($key in @('defaultRenderRoles','defaultCaptureRoles')) { foreach ($role in $beforeEndpoints.$key) {
        $after=@($afterEndpoints.$key | Where-Object { $_.role -eq $role.role })[0]
        if ($after.id -cne $role.id) { $changes+=@{flow=$key;role=$role.role;before=$role.id;after=$after.id} }
    } }
    $journal.defaultRoleChanges=$changes;$journal.defaultsUnchanged=(!$changes.Count);$journal.phase='binding-observed';Save-Phase
    Restore-InstallDefaults
    $journal.phase='binding-confirmed';Save-Phase
    Write-Output 'Exact-node binding and original output roles confirmed. Audio and rollback still need real qualification.'
} catch {
    $failure=$_.Exception.Message
    if (Test-Path -LiteralPath $out) {
        if (!$journal.createdInstanceId -and (Test-Path -LiteralPath (Join-Path $out 'created-node.jsonl'))) {
            try { $journal.unconfirmedInstanceId=Read-AuraUnconfirmedInstance -ReceiptPath (Join-Path $out 'created-node.jsonl') -Profile fxsound }
            catch { $journal.unconfirmedIdentityError=$_.Exception.Message }
        }
        if ($journal.commandsAttempted.Count) {
            try { $journal.postErrorState=Fx-State } catch { $journal.postErrorInventoryError=$_.Exception.Message }
            $observedId=if ($journal.createdInstanceId) { $journal.createdInstanceId } else { $journal.unconfirmedInstanceId }
            if ($observedId) {
                $observed=@{instanceId=$observedId;properties=@();errors=@()}
                foreach ($key in @('HardwareIds','DriverInfPath','DriverVersion','Service','ProblemCode','IsPresent')) {
                    try { $observed.properties+=@{key=$key;value=(Get-PnpDeviceProperty -InstanceId $observedId -KeyName ('DEVPKEY_Device_'+$key)).Data} }
                    catch { $observed.errors+=@{key=$key;error=$_.Exception.Message} }
                }
                $journal.postErrorNode=$observed
            }
        }
        # A returned failed/partial bind can still have created a new endpoint.
        # Recover only with its retained exact creation identity and baseline;
        # never retry a restoration which already entered its own finite pass.
        if ($Apply -and $beforeEndpoints -and $journal.createdInstanceId -and !$script:defaultRecoveryEntered) {
            try { Restore-InstallDefaults }
            catch { $journal.defaultRestorationError=$_.Exception.Message }
        }
        $journal.error=$failure;$journal.phase='stopped-error';Save-Phase
        # Retain new endpoints/defaults even if a native step partially succeeded.
        if ($journal.commandsAttempted.Count) {
            try { $null=Endpoints 'endpoints-after-error.json' } catch { $_.Exception.Message | Set-Content -LiteralPath (Join-Path $out 'after-observation-error.txt') -Encoding utf8 }
        }
    }
    throw $failure
} finally {
    if ($mutexOwned) { $mutex.ReleaseMutex() }
    if ($mutex) { $mutex.Dispose() }
    foreach ($file in $locks) { $file.Dispose() }
}
