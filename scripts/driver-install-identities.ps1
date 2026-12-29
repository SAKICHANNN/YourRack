# Pure receipt, binding and default-role validation. No machine queries/mutations.
function Assert-AuraDefaultRoleSnapshot {
    param([object]$Snapshot)
    if ($null -eq $Snapshot -or $Snapshot.streamsStarted -isnot [bool] -or $Snapshot.streamsStarted) {
        throw 'Default-role snapshot must explicitly report no streams started.'
    }
    foreach ($key in @('defaultRenderRoles','defaultCaptureRoles')) {
        $rows = @($Snapshot.$key)
        if ($rows.Count -ne 3) { throw 'Incomplete default-role snapshot.' }
        $seen = @{}
        foreach ($row in $rows) {
            if (($row.role -isnot [int] -and $row.role -isnot [long]) -or $row.role -notin @(0,1,2) -or
                $seen.ContainsKey([int]$row.role)) { throw 'Default roles must each occur exactly once.' }
            $seen[[int]$row.role] = $true
            if (($row.hresult -isnot [int] -and $row.hresult -isnot [long]) -or
                $row.hresult -lt [int]::MinValue -or $row.hresult -gt [int]::MaxValue -or
                $row.id -isnot [string] -or $row.id.IndexOf([char]0) -ge 0) { throw 'Invalid default-role result types.' }
            # Native inspector emits signed HRESULT and an always-present string.
            # Only ERROR_NOT_FOUND is absence; failed service/COM calls are not.
            if ($row.hresult -eq 0 -and ![string]::IsNullOrWhiteSpace($row.id)) { continue }
            if ($row.hresult -eq -2147023728 -and $row.id.Length -eq 0) { continue }
            throw 'Unresolved or contradictory default role; no safe absence claim.'
        }
    }
}
function Read-AuraUnconfirmedInstance {
    param([string]$ReceiptPath, [ValidateSet('aura','fxsound')][string]$Profile = 'aura')
    $pattern = if ($Profile -eq 'fxsound') { '^ROOT\\FXVAD\\[A-Z0-9_]+$' } else { '^ROOT\\AURA_VIRTUAL_AUDIO\\[A-Z0-9_]+$' }
    $file = Get-Item -LiteralPath $ReceiptPath -ErrorAction Stop
    if ($file.PSIsContainer -or $file.Length -gt 64KB -or ($file.Attributes -band [IO.FileAttributes]::ReparsePoint)) { throw 'Invalid creation receipt.' }
    $ids = @()
    foreach ($line in @(Get-Content -LiteralPath $ReceiptPath)) {
        # A torn trailing result must not erase the preceding flushed identity.
        try { $row = $line | ConvertFrom-Json -ErrorAction Stop } catch { continue }
        if ($row.phase -ceq 'before-register') {
            if ($row.instanceId -isnot [string] -or $row.instanceId -cnotmatch $pattern) { throw 'Invalid unconfirmed identity.' }
            $ids += $row.instanceId
        }
    }
    if ($ids.Count -ne 1) { throw 'No unique recorded before-registration identity.' }
    # Observation only, never completed registration, continuation or ownership.
    return $ids[0]
}
function Read-AuraCreatedInstance {
    param([string]$ReceiptPath, [ValidateSet('aura','fxsound')][string]$Profile = 'aura')
    $pattern = if ($Profile -eq 'fxsound') { '^ROOT\\FXVAD\\[A-Z0-9_]+$' } else { '^ROOT\\AURA_VIRTUAL_AUDIO\\[A-Z0-9_]+$' }
    $file = Get-Item -LiteralPath $ReceiptPath -ErrorAction Stop
    if ($file.PSIsContainer -or $file.Length -gt 64KB -or ($file.Attributes -band [IO.FileAttributes]::ReparsePoint)) { throw 'Invalid creation receipt.' }
    $rows = @(Get-Content -LiteralPath $ReceiptPath -ErrorAction Stop | ForEach-Object { $_ | ConvertFrom-Json -ErrorAction Stop })
    if ($rows.Count -ne 3 -or $rows[0].phase -cne 'begin' -or $rows[1].phase -cne 'before-register' -or $rows[2].phase -cne 'register-result') { throw 'Incomplete creation receipt; inspect before recovery or retry.' }
    if ($rows[0].instanceId -cne '' -or $rows[0].registered -isnot [bool] -or $rows[0].registered -ne $false -or
        $rows[1].registered -isnot [bool] -or $rows[1].registered -ne $false -or $rows[2].registered -isnot [bool] -or
        @($rows | Where-Object { $_.packageInstallRequested -isnot [bool] }).Count) { throw 'Receipt flags have invalid types or phases.' }
    $id = $rows[1].instanceId
    if ($id -isnot [string] -or $id -cnotmatch $pattern -or $rows[2].instanceId -cne $id -or
        $rows[2].registered -ne $true -or $rows[2].win32Error -ne 0 -or
        @($rows | Where-Object { $_.packageInstallRequested -ne $false }).Count) { throw 'Receipt does not establish a completed own-node registration.' }
    return $id
}
function Assert-AuraInstalledBinding {
    param($Node, [string]$ExpectedInstanceId, [string]$ExpectedInfHash, [string]$ExpectedVersion, [string]$InfDirectory)
    if ($Node.instanceId -cne $ExpectedInstanceId -or @($Node.hardwareIds).Count -ne 1 -or
        $Node.hardwareIds[0] -ine 'Root\AURA_VIRTUAL_AUDIO' -or $Node.present -ne $true -or
        $Node.problemCode -ne 0 -or $Node.service -ine 'AURAVirtualAudio' -or $Node.driverVersion -cne $ExpectedVersion -or
        $Node.publishedInf -notmatch '^oem[0-9]+\.inf$') { throw 'Created node has no verified expected binding.' }
    $inf = Get-Item -LiteralPath (Join-Path $InfDirectory $Node.publishedInf) -ErrorAction Stop
    if ($inf.PSIsContainer -or $inf.Length -gt 8MB -or ($inf.Attributes -band [IO.FileAttributes]::ReparsePoint) -or
        $ExpectedInfHash -notmatch '^[0-9a-fA-F]{64}$' -or (Get-FileHash -LiteralPath $inf.FullName).Hash -ine $ExpectedInfHash) { throw 'Published INF is not the reviewed payload.' }
    return $Node.publishedInf
}
