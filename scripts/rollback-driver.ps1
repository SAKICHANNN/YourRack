# Default: read-only review. Apply requires explicit exact node/package removal
# approval; never force, uninstall-all, wildcard, subtree, reboot or restore defaults.
param(
    [Parameter(Mandatory=$true)][string]$InstallDirectory,
    [Parameter(Mandatory=$true)][string]$OutputDirectory,
    [ValidateSet('aura','fxsound')][string]$Profile='aura',
    [string]$UsageInspectorSha256='',
    [switch]$DeletePackage,
    [switch]$Apply,
    [string]$ApprovedIsolatedComputer='',
    [string]$ApprovedInstanceId='',
    [string]$ApprovedPublishedInf='',
    [string]$RemovalApprovalReference='',
    [switch]$ClientsStopped,
    [string]$TransactionRoot=''
)
$ErrorActionPreference='Stop'
if ($Profile -eq 'fxsound' -and ![Environment]::Is64BitProcess) { throw 'FxSound recovery requires a 64-bit process.' }
$root=Split-Path -Parent $PSScriptRoot
. (Join-Path $PSScriptRoot 'driver-transaction-paths.ps1')
$transactionRootPath=Get-AuraTransactionRoot -TransactionRoot $TransactionRoot -WorkspaceRoot $root
$install=(Resolve-Path -LiteralPath $InstallDirectory).Path
$out=Get-AuraFreshTransactionOutput -OutputDirectory $OutputDirectory -TransactionRoot $transactionRootPath
foreach ($path in @($install,$out)) {
    $ancestor=$path
    while ($ancestor) {
        if ((Test-Path -LiteralPath $ancestor) -and ((Get-Item -LiteralPath $ancestor -Force).Attributes -band [IO.FileAttributes]::ReparsePoint)) { throw 'Reparse ancestry is not accepted.' }
        $ancestor=[IO.Path]::GetDirectoryName($ancestor)
    }
}
New-Item -ItemType Directory -Path $out | Out-Null
. (Join-Path $PSScriptRoot 'driver-install-identities.ps1')
. (Join-Path $PSScriptRoot 'driver-rollback-scope.ps1')
. (Join-Path $PSScriptRoot 'driver-store-inventory.ps1')
$locks=@(); $phaseNumber=0
$report=[ordered]@{mode='first-install rollback review';phase='started';applyRequested=[bool]$Apply;
    profile=$Profile;
    deletePackageRequested=[bool]$DeletePackage;commandsAttempted=@();commandsCompleted=@();queries=@();
    nodeRemovalVerified=$false;packageRemovalVerified=$false;defaultsRestored=$false;audioVerified=$false;rollbackVerified=$false;error=$null}
function Save-Review {
    $path=Join-Path $out ("phase-"+$script:phaseNumber.ToString('D2')+'.json')
    $bytes=[Text.Encoding]::UTF8.GetBytes(($report | ConvertTo-Json -Depth 12))
    $stream=New-Object IO.FileStream($path,[IO.FileMode]::CreateNew,[IO.FileAccess]::Write,[IO.FileShare]::None)
    try { $stream.Write($bytes,0,$bytes.Length); $stream.Flush($true) } finally { $stream.Dispose() }
    $script:phaseNumber++
}
function Lock-Input([string]$Path) {
    $file=Get-Item -LiteralPath $Path -ErrorAction Stop
    if ($file.PSIsContainer -or $file.Length -gt 16MB -or ($file.Attributes -band [IO.FileAttributes]::ReparsePoint)) { throw 'Invalid bounded record/payload.' }
    $script:locks += (New-Object IO.FileStream($file.FullName,[IO.FileMode]::Open,[IO.FileAccess]::Read,[IO.FileShare]::Read))
    return $file.FullName
}
function Query-Usage([string]$Name) {
    $queryInf=if ($scope.publishedInf) { $scope.publishedInf.ToLowerInvariant() } else { 'oem0.inf' }
    & $usageTool $queryInf $scope.instanceId *> (Join-Path $out ($Name+'.json'))
    if ($LASTEXITCODE -ne 0) { throw 'Current device usage enumeration failed; inspect retained evidence.' }
    return (Get-Content -LiteralPath (Join-Path $out ($Name+'.json')) -Raw | ConvertFrom-Json)
}
function Check-Package {
    $name='export-'+$script:phaseNumber.ToString('D2')
    $directory=Join-Path $out $name; New-Item -ItemType Directory -Path $directory | Out-Null
    $saved=$ErrorActionPreference
    try { $ErrorActionPreference='Continue'; & $pnp /export-driver $scope.publishedInf $directory *> (Join-Path $out ($name+'.log')); $queryExit=$LASTEXITCODE }
    finally { $ErrorActionPreference=$saved }
    $report.queries += @{name=$name;exitCode=$queryExit}
    if ($queryExit -ne 0) { throw 'Exact package export failed; no removal permitted.' }
    # Enumerate generated export directories without following any reparse node.
    $pending=@($directory); $files=@(); $directories=0
    while ($pending.Count) {
        $current=$pending[0]; $pending=@($pending | Select-Object -Skip 1)
        if (++$directories -gt 32) { throw 'Unexpected export layout.' }
        foreach ($item in @(Get-ChildItem -LiteralPath $current -Force)) {
            if ($item.Attributes -band [IO.FileAttributes]::ReparsePoint) { throw 'Reparse export layout rejected.' }
            if ($item.PSIsContainer) { $pending += $item.FullName } else { $files += $item }
        }
    }
    $manifest=@()
    foreach ($file in $files) {
        if ($file.Length -gt 16MB) { throw 'Unexpected export file size.' }
        $manifest += @{name=$file.Name;sha256=(Get-FileHash -LiteralPath $file.FullName).Hash}
    }
    Assert-AuraExportManifest $scope.files $manifest
}
function Remove-Exact([string[]]$Arguments,[string]$Name) {
    $report.phase="before-$Name"; $report.commandsAttempted += @{arguments=$Arguments}; Save-Review
    $saved=$ErrorActionPreference
    try { $ErrorActionPreference='Continue'; & $pnp @Arguments *> (Join-Path $out ($Name+'.log')); $nativeExit=$LASTEXITCODE }
    finally { $ErrorActionPreference=$saved }
    $report.commandsCompleted += @{name=$Name;exitCode=$nativeExit}; $report.phase="after-$Name"; Save-Review
    if ($nativeExit -ne 0) { throw "$Name exit${nativeExit}: stop without force, retry or reboot." }
}
try {
    Save-Review
    # Hold the parent's actual lifetime lock exclusively. Orphaned native
    # children do not inherit it: scope ALSO requires terminal parent evidence
    # and a returned exit record for every attempted actuator.
    $owner=Get-Item -LiteralPath (Join-Path $install 'install-owner.lock') -ErrorAction Stop
    if ($owner.Length -ne 0 -or ($owner.Attributes -band [IO.FileAttributes]::ReparsePoint)) { throw 'Unknown installer lifetime lock.' }
    $locks += (New-Object IO.FileStream($owner.FullName,[IO.FileMode]::Open,[IO.FileAccess]::Read,[IO.FileShare]::None))
    $phases=@(Get-ChildItem -LiteralPath $install -Filter 'phase-*.json' | Sort-Object Name)
    if (!$phases.Count -or $phases.Count -gt 64) { throw 'Missing/incomplete install records.' }
    $record=$null
    for ($i=0;$i -lt $phases.Count;$i++) {
        if ($phases[$i].Name -cne ('phase-'+$i.ToString('D2')+'.json')) { throw 'Noncontiguous transaction records.' }
        $path=Lock-Input $phases[$i].FullName
        $record=Get-Content -LiteralPath $path -Raw | ConvertFrom-Json
    }
    if ($record.computer -cne [Environment]::MachineName) { throw 'Install evidence belongs to another computer.' }
    $trusted=if ($Profile -eq 'fxsound') { $record.windowsDriverTrustPassedOnPreparationHost -eq $true } else { $record.signatureVerified -eq $true }
    if ($record.applyRequested -ne $true -or !$trusted -or !$record.createdInstanceId) { throw 'No trusted completed node creation in this transaction; no rollback mutation is eligible.' }
    $beforePath=Lock-Input (Join-Path $install 'before/summary.json')
    if ((Get-FileHash -LiteralPath $beforePath).Hash -ine $record.beforeInventorySha256) { throw 'Before inventory is missing or changed.' }
    $before=Get-Content -LiteralPath $beforePath -Raw | ConvertFrom-Json
    $fxBefore=$null
    if ($Profile -eq 'fxsound') {
        $fxPath=Lock-Input (Join-Path $install 'inventory-before.json')
        if ($record.fxBeforeInventorySha256 -notmatch '^[0-9a-fA-F]{64}$' -or
            (Get-FileHash -LiteralPath $fxPath).Hash -ine $record.fxBeforeInventorySha256) { throw 'FxSound before-state missing or changed.' }
        $fxBefore=Get-Content -LiteralPath $fxPath -Raw | ConvertFrom-Json
    }
    $receipt=Lock-Input (Join-Path $install 'created-node.jsonl')
    $id=Read-AuraCreatedInstance -ReceiptPath $receipt -Profile $Profile
    $scope=Get-AuraRollbackScope $record $before $id ([bool]$DeletePackage) -Profile $Profile -FxBefore $fxBefore
    foreach ($file in $scope.files) {
        $payload=if ($Profile -eq 'fxsound') { 'prepared/payload/' } else { 'payload/' }
        $path=Lock-Input (Join-Path $install ($payload+$file.name))
        if ((Get-FileHash -LiteralPath $path).Hash -ine $file.sha256) { throw 'Retained return payload changed.' }
    }
    $report.scope=$scope
    $retainedUsage=Join-Path $install 'prepared/payload/AuraDriverUsageInspect.exe'
    $hasRetainedUsage=$Profile -eq 'fxsound' -and (Test-Path -LiteralPath $retainedUsage)
    if ($Profile -eq 'fxsound') {
        foreach ($field in @('rollbackUsageInspectorStaged','privateRuntimeStaged')) {
            if ($null -ne $record.$field -and $record.$field -isnot [bool]) { throw 'Invalid recorded recovery staging flags.' }
        }
        if ($record.rollbackUsageInspectorStaged -eq $true -and !$hasRetainedUsage) { throw 'Recorded retained recovery tool is missing; no legacy fallback.' }
    }
    if ($hasRetainedUsage) {
        # A retained tool, even a bad one, must never silently fall back to build.
        $ancestor=[IO.Path]::GetDirectoryName($retainedUsage)
        while ($ancestor) {
            if ((Get-Item -LiteralPath $ancestor -Force).Attributes -band [IO.FileAttributes]::ReparsePoint) { throw 'Reparse recovery tool ancestry rejected.' }
            $ancestor=[IO.Path]::GetDirectoryName($ancestor)
        }
        $usageTool=Lock-Input $retainedUsage
        if ((Get-FileHash -LiteralPath $usageTool).Hash -ine 'ba7dfa29fa74850397620343baa928ef1f223599af9edd649fd8ccea6de339b6') { throw 'Retained recovery usage-inspector bytes changed.' }
        $runtimeExpected=@{
            'msvcp140.dll'='0f885b509a685d2bbfa652fed26b5fb31d88fbdab0a978c641d1c7b8aa460aa9'
            'vcruntime140.dll'='d5e4d9a3e835fa679450145d6a7d94e36573a509317111904d9b3712c30d9066'
            'vcruntime140_1.dll'='1f2d41c4aa5db0bc33ebf7b66d72943a817d7ce6cbe880502a9403823633093f'
        }
        $runtimeDirectory=Split-Path -Parent $usageTool
        $runtimeCount=@($runtimeExpected.Keys | Where-Object { Test-Path -LiteralPath (Join-Path $runtimeDirectory $_) }).Count
        if ($record.privateRuntimeStaged -eq $true -and $runtimeCount -ne $runtimeExpected.Count) { throw 'Recorded private recovery runtime is missing or incomplete.' }
        if ($runtimeCount -ne 0 -and $runtimeCount -ne $runtimeExpected.Count) { throw 'Incomplete retained recovery runtime set.' }
        foreach ($name in $runtimeExpected.Keys) {
            if (!$runtimeCount) { break }
            $runtimePath=Lock-Input (Join-Path $runtimeDirectory $name)
            if ((Get-FileHash -LiteralPath $runtimePath).Hash -ine $runtimeExpected[$name]) { throw 'Retained recovery runtime bytes changed.' }
        }
        $report.usageInspectorSource='retained-transaction'
        $report.privateRuntimeStaged=[bool]$runtimeCount
    } else {
        $toolPath=if ($Profile -eq 'fxsound') { 'build/windows-x64/Release/AuraDriverUsageInspect.exe' } else { 'build/Release/AuraDriverUsageInspect.exe' }
        $usageTool=Lock-Input (Join-Path $root $toolPath)
        $report.usageInspectorSource='legacy-build'
    }
    if ($Profile -eq 'fxsound' -and ($UsageInspectorSha256 -notmatch '^[0-9a-fA-F]{64}$' -or
        (Get-FileHash -LiteralPath $usageTool).Hash -ine $UsageInspectorSha256)) { throw 'Reviewed usage-inspector bytes required for FxSound recovery.' }
    $pnp=Join-Path ([Environment]::GetFolderPath('System')) 'pnputil.exe'
    $usage=Query-Usage 'usage-before'
    if ($usage.ownExists -eq $false) {
        Assert-AuraRollbackUsage $usage $scope $true; $report.nodeAlreadyAbsent=$true
    } else {
        Assert-AuraRollbackUsage $usage $scope $false
        $hardware=@((Get-PnpDeviceProperty -InstanceId $scope.instanceId -KeyName 'DEVPKEY_Device_HardwareIds' -ErrorAction Stop).Data)
        $expectedHardware=if ($Profile -eq 'fxsound') { 'Root\FXVAD' } else { 'Root\AURA_VIRTUAL_AUDIO' }
        if ($hardware.Count -ne 1 -or $hardware[0] -ine $expectedHardware) { throw 'Current node no longer has the own exact hardware identity.' }
    }
    if ($DeletePackage) { Check-Package }
    $report.phase='reviewed-current-state'; Save-Review
    if (!$Apply) { Write-Output 'Read-only rollback review prepared; no removal attempted.'; return }
    if ($ApprovedIsolatedComputer -cne [Environment]::MachineName -or $ApprovedInstanceId -cne $scope.instanceId -or
        ($DeletePackage -and $ApprovedPublishedInf -ine $scope.publishedInf) -or !$ClientsStopped -or [string]::IsNullOrWhiteSpace($RemovalApprovalReference)) { throw 'Separate exact removal approval, selected target and stopped clients are required.' }
    $principal=New-Object Security.Principal.WindowsPrincipal([Security.Principal.WindowsIdentity]::GetCurrent())
    if (!$principal.IsInRole([Security.Principal.WindowsBuiltInRole]::Administrator)) { throw 'Removal requires already elevated administrator; no elevation requested.' }
    # A persistent create-new claim prevents another apply after this parent
    # dies while a native removal child might still run. Never automatically
    # clear it, retry, or treat its presence as a live-process assertion.
    $claim=New-Object IO.FileStream((Join-Path $install 'rollback-apply.claim'),[IO.FileMode]::CreateNew,[IO.FileAccess]::Write,[IO.FileShare]::None)
    $locks += $claim
    $claimBytes=[Text.Encoding]::UTF8.GetBytes((@{outputDirectory=$out;instanceId=$scope.instanceId;publishedInf=$scope.publishedInf;deletePackage=[bool]$DeletePackage;approvalReference=$RemovalApprovalReference} | ConvertTo-Json))
    $claim.Write($claimBytes,0,$claimBytes.Length); $claim.Flush($true)
    $usage=Query-Usage 'usage-recheck'
    if ($report.nodeAlreadyAbsent -eq $true) { Assert-AuraRollbackUsage $usage $scope $true }
    else {
        Assert-AuraRollbackUsage $usage $scope $false
        Remove-Exact @('/remove-device',$scope.instanceId) 'remove-node'
    }
    $usage=Query-Usage 'usage-after-node'; Assert-AuraRollbackUsage $usage $scope $true
    $report.nodeRemovalVerified=$report.nodeAlreadyAbsent -ne $true; $report.nodeAbsenceObserved=$true; $report.phase='node-absent'; Save-Review
    if ($DeletePackage) {
        Check-Package
        Remove-Exact @('/delete-driver',$scope.publishedInf) 'remove-package'
        if (Test-Path -LiteralPath (Join-Path $env:windir ('INF/'+$scope.publishedInf))) { throw 'Published INF still exists; package removal not verified.' }
        $storeOut=Join-Path $out 'store-after'; New-Item -ItemType Directory -Path $storeOut | Out-Null
        $store=Get-AuraDriverStoreInventory -Directory $storeOut
        if (!$store.complete -or @($store.publishedInfHashes.name) -icontains $scope.publishedInf) { throw 'Complete driver-store absence not verified.' }
        $report.packageRemovalVerified=$true
    }
    $report.phase='removal-observed'; Save-Review
    Write-Output 'Exact removal observations recorded; reboot/defaults/physical playback recovery still unqualified.'
} catch {
    $report.error=$_.Exception.Message; $report.phase='stopped-error'; Save-Review; throw
} finally { foreach ($lock in $locks) { $lock.Dispose() } }
