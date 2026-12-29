# Local deployment preparation only. Never installs, elevates, removes devices,
# changes defaults/security, imports certificates or reboots. No public bundle.
param(
    [Parameter(Mandatory=$true)][string]$DriverDirectory,
    [Parameter(Mandatory=$true)][string]$RootCreator,
    [Parameter(Mandatory=$true)][string]$EndpointInspector,
    [Parameter(Mandatory=$true)][string]$TrustInspector,
    [Parameter(Mandatory=$true)][string]$OutputDirectory,
    [Parameter(Mandatory=$true)][ValidatePattern('^[0-9a-fA-F]{64}$')][string]$RootCreatorSha256,
    [Parameter(Mandatory=$true)][ValidatePattern('^[0-9a-fA-F]{64}$')][string]$EndpointInspectorSha256,
    [Parameter(Mandatory=$true)][ValidatePattern('^[0-9a-fA-F]{64}$')][string]$TrustInspectorSha256,
    [string]$RuntimeDirectory = '',
    [string]$UsageInspector = '',
    [string]$TransactionRoot = ''
)
$ErrorActionPreference = 'Stop'
$root = Split-Path -Parent $PSScriptRoot
. (Join-Path $PSScriptRoot 'driver-install-identities.ps1')
. (Join-Path $PSScriptRoot 'driver-transaction-paths.ps1')
$transactionRootPath = Get-AuraTransactionRoot -TransactionRoot $TransactionRoot -WorkspaceRoot $root
$out = Get-AuraFreshTransactionOutput -OutputDirectory $OutputDirectory -TransactionRoot $transactionRootPath
function Assert-RegularPath([string]$Path,[bool]$Directory) {
    $item = Get-Item -LiteralPath $Path -Force
    if ($item.PSIsContainer -ne $Directory) { throw 'Wrong file/directory kind.' }
    $ancestor = $item.FullName
    while ($ancestor) {
        if ((Get-Item -LiteralPath $ancestor -Force).Attributes -band [IO.FileAttributes]::ReparsePoint) { throw 'Reparse ancestry is not a deployment input.' }
        $ancestor = [IO.Path]::GetDirectoryName($ancestor)
    }
    return $item.FullName
}
$driver = Assert-RegularPath $DriverDirectory $true
$creator = Assert-RegularPath $RootCreator $false
$inspector = Assert-RegularPath $EndpointInspector $false
$trustInspectorPath = Assert-RegularPath $TrustInspector $false
$null = Assert-RegularPath ([IO.Path]::GetDirectoryName($out)) $true
$expected = [ordered]@{
    'fxvad.inf'='ba175cfddd91b87bdda3f1df2a70249e1742e846b843381eb0438b70f91a110a'
    'fxvad.sys'='425629b6309000013e8cd1a9b827bee365d21c9f743873aadd0c3bc96a999d2a'
    'fxvadntamd64.cat'='25c8dae186155d20f74feedefb4f84161e4215925b8fd0c898f68f3e50ebcd7d'
}
$files = @()
$locks = @()
try {
    foreach ($entry in @(@{name='AuraRootDeviceTool.exe';path=$creator;sha=$RootCreatorSha256}, @{name='AuraWasapiInspect.exe';path=$inspector;sha=$EndpointInspectorSha256}, @{name='AuraFxPackageInspect.exe';path=$trustInspectorPath;sha=$TrustInspectorSha256})) {
        $locks += [IO.File]::Open($entry.path,[IO.FileMode]::Open,[IO.FileAccess]::Read,[IO.FileShare]::Read)
        if ((Get-FileHash -LiteralPath $entry.path).Hash -ine $entry.sha) { throw 'Reviewed helper bytes changed.' }
        $files += $entry
    }
    foreach ($name in $expected.Keys) {
        $path = Assert-RegularPath (Join-Path $driver $name) $false
        if ((Get-Item -LiteralPath $path).Length -gt 16MB) { throw 'Unexpectedly large payload.' }
        $locks += [IO.File]::Open($path,[IO.FileMode]::Open,[IO.FileAccess]::Read,[IO.FileShare]::Read)
        if ((Get-FileHash -LiteralPath $path).Hash -ine $expected[$name]) { throw "Unqualified payload bytes: $name" }
        $files += @{name=$name;path=$path;sha=$expected[$name]}
    }
    $runtimeExpected = [ordered]@{
        'msvcp140.dll'='0f885b509a685d2bbfa652fed26b5fb31d88fbdab0a978c641d1c7b8aa460aa9'
        'vcruntime140.dll'='d5e4d9a3e835fa679450145d6a7d94e36573a509317111904d9b3712c30d9066'
        'vcruntime140_1.dll'='1f2d41c4aa5db0bc33ebf7b66d72943a817d7ce6cbe880502a9403823633093f'
    }
    if ($RuntimeDirectory) {
        $runtime = Assert-RegularPath $RuntimeDirectory $true
        foreach ($name in $runtimeExpected.Keys) {
            $path = Assert-RegularPath (Join-Path $runtime $name) $false
            $locks += [IO.File]::Open($path,[IO.FileMode]::Open,[IO.FileAccess]::Read,[IO.FileShare]::Read)
            if ((Get-FileHash -LiteralPath $path).Hash -ine $runtimeExpected[$name]) { throw 'Unreviewed private runtime bytes.' }
            $signature = Get-AuthenticodeSignature -LiteralPath $path
            if ($signature.Status -ne 'Valid' -or $signature.SignerCertificate.Subject -notmatch 'O=Microsoft Corporation(,|$)') {
                throw 'Private runtime requires a valid Microsoft signature.'
            }
            $files += @{name=$name;path=$path;sha=$runtimeExpected[$name]}
        }
    }
    if ($UsageInspector) {
        $usage = Assert-RegularPath $UsageInspector $false
        $usageSha = 'ba7dfa29fa74850397620343baa928ef1f223599af9edd649fd8ccea6de339b6'
        $locks += [IO.File]::Open($usage,[IO.FileMode]::Open,[IO.FileAccess]::Read,[IO.FileShare]::Read)
        if ((Get-FileHash -LiteralPath $usage).Hash -ine $usageSha) { throw 'Unreviewed recovery usage-inspector bytes.' }
        $files += @{name='AuraDriverUsageInspect.exe';path=$usage;sha=$usageSha}
    }
    New-Item -ItemType Directory -Path $out | Out-Null
    @{completed=$false;installedByThisPreparation=$false} | ConvertTo-Json | Set-Content -LiteralPath (Join-Path $out 'preparation-status.json') -Encoding utf8
    $payload = Join-Path $out 'payload'
    New-Item -ItemType Directory -Path $payload | Out-Null
    $manifest = @()
    foreach ($entry in $files) {
        $dest = Join-Path $payload $entry.name
        Copy-Item -LiteralPath $entry.path -Destination $dest
        $locks += [IO.File]::Open($dest,[IO.FileMode]::Open,[IO.FileAccess]::Read,[IO.FileShare]::Read)
        if ((Get-FileHash -LiteralPath $dest).Hash -ine $entry.sha) { throw 'Staged bytes changed.' }
        $manifest += @{name=$entry.name;sha256=$entry.sha.ToLowerInvariant();bytes=(Get-Item -LiteralPath $dest).Length}
    }
    $manifest | ConvertTo-Json -Depth 4 | Set-Content -LiteralPath (Join-Path $out 'manifest.json') -Encoding utf8
    # Native explicit-CAT member/trust check requires no SignTool/WDK on the target.
    # Raw byte pins above remain required: PE catalog hashes omit some fields.
    & (Join-Path $payload 'AuraFxPackageInspect.exe') $payload (Join-Path $out 'package-trust.json') *> (Join-Path $out 'package-trust.log')
    if ($LASTEXITCODE -ne 0) { throw 'Fresh Windows catalog/member/driver trust check failed.' }
    $trust = Get-Content -LiteralPath (Join-Path $out 'package-trust.json') -Raw -Encoding utf8 | ConvertFrom-Json
    if ($trust.passed -ne $true -or $trust.installedByThisInspection -ne $false -or $trust.audioStreamsStarted -ne $false -or
        $trust.catalogAuthenticode.status -ne '0x0' -or $trust.catalogAuthenticode.closeStatus -ne '0x0' -or @($trust.members).Count -ne 2) { throw 'Incomplete native trust result.' }
    foreach ($name in @('fxvad.inf','fxvad.sys')) {
        $members = @($trust.members | Where-Object { $_.name -ceq $name })
        if ($members.Count -ne 1 -or $members[0].authenticode.status -ne '0x0' -or $members[0].authenticode.closeStatus -ne '0x0' -or
            $members[0].driverTrust.status -ne '0x0' -or $members[0].driverTrust.closeStatus -ne '0x0') { throw 'Member trust or cleanup not confirmed.' }
    }
    & (Join-Path $payload 'AuraWasapiInspect.exe') (Join-Path $out 'endpoints-before.json') *> (Join-Path $out 'endpoint-inspector.log')
    if ($LASTEXITCODE -ne 0) { throw 'Read-only endpoint inspection failed.' }
    $endpoints = Get-Content -LiteralPath (Join-Path $out 'endpoints-before.json') -Raw -Encoding utf8 | ConvertFrom-Json
    Assert-AuraDefaultRoleSnapshot $endpoints
    $nodes = @()
    foreach ($node in @(Get-PnpDevice | Where-Object { $_.InstanceId.StartsWith('ROOT\',[StringComparison]::OrdinalIgnoreCase) })) {
        $ids = @((Get-PnpDeviceProperty -InstanceId $node.InstanceId -KeyName 'DEVPKEY_Device_HardwareIds').Data)
        if ($ids -icontains 'Root\FXVAD' -or $ids -icontains '*FXVAD') { $nodes += @{instanceId=$node.InstanceId;status=$node.Status.ToString();hardwareIds=$ids} }
    }
    $packages = @()
    foreach ($file in @(Get-ChildItem -LiteralPath (Join-Path $env:windir 'INF') -Filter 'oem*.inf' -File)) {
        if ((Get-Content -LiteralPath $file.FullName -Raw).IndexOf('FXVAD',[StringComparison]::OrdinalIgnoreCase) -ge 0) { $packages += @{name=$file.Name;sha256=(Get-FileHash -LiteralPath $file.FullName).Hash} }
    }
    # A stale service key also excludes first-install. Query failures must not
    # silently become an absent-service claim.
    $serviceKey = 'Registry::HKEY_LOCAL_MACHINE\SYSTEM\CurrentControlSet\Services\FXVAD'
    $servicePresent = Test-Path -LiteralPath $serviceKey -ErrorAction Stop
    if ($servicePresent) { $null = Get-Item -LiteralPath $serviceKey -ErrorAction Stop }
    $firstInstallEligible = !$nodes.Count -and !$packages.Count -and !$servicePresent
    $key = 'Registry::HKEY_LOCAL_MACHINE\SYSTEM\CurrentControlSet\Control\MediaCategories\{6518B5E9-772E-48E2-B110-1752F65934E8}'
    $registryBefore = @{path=$key;keyPresent=(Test-Path -LiteralPath $key);valuePresent=$false;value=$null;kind=$null}
    if ($registryBefore.keyPresent) {
        $item = Get-Item -LiteralPath $key
        if ($item.GetValueNames() -contains 'Name') { $registryBefore.valuePresent=$true; $registryBefore.value=$item.GetValue('Name',$null,[Microsoft.Win32.RegistryValueOptions]::DoNotExpandEnvironmentNames); $registryBefore.kind=$item.GetValueKind('Name').ToString() }
    }
    $registryBefore | ConvertTo-Json | Set-Content -LiteralPath (Join-Path $out 'media-category-before.json') -Encoding utf8
    # Do not emit the obsolete global PnPUtil /install sequence. The separate
    # entry point stages without /install and binds only its recorded own node.
    $proposedCommands = @()
    $review = [ordered]@{mode='local preparation only';createdUtc=[DateTime]::UtcNow.ToString('o');preparationHostBuild=[Environment]::OSVersion.Version.Build;
        streamsStarted=$false;installedByThisPreparation=$false;deploymentReady=$false;firstInstallEligible=$firstInstallEligible;
        privateRuntimeStaged=[bool]$RuntimeDirectory;ambientVcRuntimeRequired=![bool]$RuntimeDirectory;
        rollbackUsageInspectorStaged=[bool]$UsageInspector;
        runtimeDeployment='application-local when supplied; no system runtime installation';
        installationEntryPoint='scripts/install-fxsound.ps1';
        existingNodes=$nodes;existingPackages=$packages;servicePresent=[bool]$servicePresent;
        catalogAuthenticodeProviderStatus=$trust.catalogAuthenticode.status;freshKernelPolicyVerified=$false;
        windowsCatalogMemberTrustPassedOnPreparationHost=$true;windowsDriverTrustProviderPassedOnPreparationHost=$true;nativeTrustReport='package-trust.json';
        revocationPolicyRequested='cache-only whole-chain excluding root';
        onlineRevocationVerified=$false;runtimeCodeIntegrityVerified=$false;
        sourceBinaryCorrespondenceVerified=$false;redistributionQualified=$false;defaultsSnapshot='endpoints-before.json';
        requiredBeforeApply=@('Separate driver-install approval','Fresh exact INF/SYS/CAT and target/runtime policy qualification','Fresh absent device/package/service inventory','Current defaults and recovery target','Actual helper registration/binding/rollback qualification');
        proposedCommands=$proposedCommands;
        automaticRollback=$false;rebootRequested=$false}
    $review | ConvertTo-Json -Depth 8 | Set-Content -LiteralPath (Join-Path $out 'review.json') -Encoding utf8
    @'
# Local FxSound ingress installation review

Preparation only; no Apply mode. Do not run first-install commands if review.json
reports existing devices, packages or service. Do not remove those to make it pass.
This directory is a local review bundle, not a redistributable installer.

Before applying, recheck approval, exact payload/helper hashes, catalog membership
and kernel/target policy, current inventory/defaults and recovery availability.
AuraFxPackageInspect checks explicit-CAT membership and Windows trust providers
requesting cached whole-chain revocation information. Raw payload hashes are pinned
separately. It needs no SDK/SignTool, never installs/registers a catalog, and does
not prove online revocation, runtime Code Integrity or successful kernel loading.
Use scripts/install-fxsound.ps1 after separate exact-target approval. That entry
point creates one own ROOT identity, stages the reviewed INF with /add-driver
without /install, then uses the reviewed binder for that exact instance only.
Do not run a broad PnPUtil /install command, force ranking, weaken security,
automatically retry creation or reboot. This review alone is not an Apply path.

Native helpers require the VC++ runtime. With -RuntimeDirectory, three fixed-hash,
Microsoft-signed x64 DLLs are copied beside them; otherwise the review explicitly
requires an existing compatible runtime. Windows system/UCRT prerequisites still
apply. No runtime installer is run. Private DLLs retain Microsoft licensing and
must be serviced with the application; this is not public redistribution approval.

With -UsageInspector, the fixed-hash recovery checker is retained in payload.
The installer preserves it and rollback-driver.ps1 uses that transaction copy
before considering a legacy build path. This does not authorize removal or
prove successful rollback. Carry the repository scripts with the retained
transaction; a payload alone is not a standalone recovery application.

Record the new instance ID, hardware ID, published OEM INF, service, problem code,
installed SYS hash and any reboot request. Installation success alone does not
prove audio. Read all six defaults again; restore only install-affected choices
still pointing at the newly identified endpoint, preserve concurrent changes,
and require post-restoration readback. Endpoint names alone are not ownership.

Recovery is exact-instance removal after current binding/ownership checks and
stopping only the owned audio route. Package removal requires a uniquely new
OEM INF, exact exported INF/SYS/CAT and a complete all-device usage check. Never
use /force, /uninstall across other devices, wildcards or automatic reboot.
The MediaCategories Name value must be restored only if its current value is
the installed value and the retained prior value/kind is unambiguous. Preserve
ambiguous state and receipts rather than guessing or deleting unrelated data.

This helper's registration/binding/rollback still needs real target qualification.
Prior DevGen-based installation does not prove this helper path. Source/binary
correspondence and redistribution remain unresolved; no public driver bundle.

API source: https://learn.microsoft.com/en-us/windows-hardware/drivers/devtest/pnputil-command-syntax
'@ | Set-Content -LiteralPath (Join-Path $out 'REVIEW.md') -Encoding utf8
    @{completed=$true;installedByThisPreparation=$false} | ConvertTo-Json | Set-Content -LiteralPath (Join-Path $out 'preparation-status.json') -Encoding utf8
    Write-Output "Prepared local review; firstInstallEligible=$firstInstallEligible; deploymentReady=false; installedByThisPreparation=false."
} finally {
    foreach ($handle in $locks) { $handle.Dispose() }
}
