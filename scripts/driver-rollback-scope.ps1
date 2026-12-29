# Pure checks. A scope still requires separate exact removal authorization and
# current-state checks; artifacts are not cryptographic ownership certificates.
function Get-AuraRollbackScope {
    param($Record,$Before,[string]$CreatedId,[bool]$DeletePackage,[ValidateSet('aura','fxsound')][string]$Profile='aura',$FxBefore=$null)
    $fx=$Profile -eq 'fxsound'
    $trusted=if ($fx) { $Record.windowsDriverTrustPassedOnPreparationHost -eq $true } else { $Record.signatureVerified -eq $true }
    $pattern=if ($fx) { '^ROOT\\FXVAD\\[A-Z0-9_]+\z' } else { '^ROOT\\AURA_VIRTUAL_AUDIO\\[A-Z0-9_]+$' }
    $names=if ($fx) { @('fxvad.inf','fxvad.sys','fxvadntamd64.cat') } else { @('AURAVirtualAudio.inf','AURAVirtualAudio.sys','AURAVirtualAudio.cat') }
    $absent=if ($fx) { $null -ne $FxBefore -and $FxBefore.nodes -is [array] -and $FxBefore.packages -is [array] -and
        $FxBefore.nodes.Count -eq 0 -and $FxBefore.packages.Count -eq 0 -and $FxBefore.servicePresent -is [bool] -and !$FxBefore.servicePresent }
        else { @($Before.candidates).Count -eq 0 }
    if ($Record.phase -cnotin @('binding-confirmed','stopped-error') -or
        @($Record.commandsAttempted).Count -ne @($Record.commandsCompleted).Count -or
        $Record.applyRequested -isnot [bool] -or !$Record.applyRequested -or !$trusted -or
        $Record.createdInstanceId -cne $CreatedId -or $CreatedId -cnotmatch $pattern -or
        $Before.complete -ne $true -or !$absent -or
        @($Record.commandsCompleted | Where-Object { $_.name -ceq 'create-node' -and $_.exitCode -eq 0 }).Count -ne 1) { throw 'No completed first-install creation scope; unconfirmed intent is observation only.' }
    $files=@($Record.files)
    if ($files.Count -ne 3) { throw 'Missing reviewed signing-return hashes.' }
    foreach ($name in $names) {
        $entry=@($files | Where-Object { $_.name -ceq $name })
        if ($entry.Count -ne 1 -or $entry[0].sha256 -notmatch '^[0-9a-fA-F]{64}$') { throw 'Invalid reviewed payload identity.' }
    }
    if ($fx) {
        $fixed=@{'fxvad.inf'='ba175cfddd91b87bdda3f1df2a70249e1742e846b843381eb0438b70f91a110a';'fxvad.sys'='425629b6309000013e8cd1a9b827bee365d21c9f743873aadd0c3bc96a999d2a';'fxvadntamd64.cat'='25c8dae186155d20f74feedefb4f84161e4215925b8fd0c898f68f3e50ebcd7d'}
        foreach ($file in $files) { if ($file.sha256 -ine $fixed[$file.name]) { throw 'FxSound recovery is limited to the reviewed fixed package bytes.' } }
    }
    $oem=$Record.stagedPublishedInf
    if ($DeletePackage -and ($oem -notmatch '^oem[0-9]+\.inf$' -or
        @($Before.publishedInfHashes.name) -icontains $oem -or $Record.afterInventoryComplete -ne $true -or
        @($Record.newPackageCandidates).Count -ne 1 -or $Record.newPackageCandidates[0].publishedInf -ine $oem -or
        $Record.newPackageCandidates[0].infSha256 -ine @($files | Where-Object { $_.name -ceq $names[0] })[0].sha256)) { throw 'No unique recorded stage scope for package deletion; failure candidates do not grant ownership.' }
    return @{instanceId=$CreatedId;publishedInf=$oem;files=$files;deletePackage=$DeletePackage;ownershipAutomaticallyProven=$false}
}
function Assert-AuraRollbackUsage {
    param($Usage,$Scope,[bool]$AfterNodeRemoval)
    if ($Usage.complete -ne $true -or $Usage.streamsStarted -ne $false) { throw 'Current all-device usage is incomplete.' }
    if ($AfterNodeRemoval) {
        if ($Usage.ownExists -ne $false -or ($Scope.deletePackage -and @($Usage.users).Count)) { throw 'Node is still known or package still has device users.' }
    } else {
        if ($Usage.ownExists -ne $true -or $Usage.ownInfKnown -ne $true -or
            ($Usage.ownInf -ne '' -and $Usage.ownInf -ine $Scope.publishedInf) -or
            ($Scope.deletePackage -and @($Usage.users | Where-Object { $_ -cne $Scope.instanceId }).Count)) { throw 'Unknown/rebound node or another package user; no automatic rollback.' }
    }
}
function Assert-AuraExportManifest {
    param($Expected,$Observed)
    foreach ($file in @($Expected)) {
        $found=@($Observed | Where-Object { $_.name -ieq $file.name })
        if ($found.Count -ne 1 -or $found[0].sha256 -ine $file.sha256) { throw 'Current exported INF/SYS/CAT differ from the reviewed return; package may have been replaced.' }
    }
}
