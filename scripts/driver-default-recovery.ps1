# Pure install-default policy. No native API, process, registry or file actions.
# Caller dot-loads driver-install-identities.ps1 and owns the three callbacks.
function Test-AuraRecoveryInt32($Value) {
    return (($Value -is [int] -or $Value -is [long]) -and $Value -ge [int]::MinValue -and $Value -le [int]::MaxValue)
}
function Test-AuraRecoveryId($Value) {
    return ($Value -is [string] -and ![string]::IsNullOrWhiteSpace($Value) -and $Value.Length -le 32767 -and $Value.IndexOf([char]0) -lt 0)
}
function Copy-AuraRecoverySnapshot($Value) {
    if ($null -eq $Value) { return $null }
    return ($Value | ConvertTo-Json -Depth 64 -Compress -ErrorAction Stop | ConvertFrom-Json -ErrorAction Stop)
}
function Get-AuraRecoveryEndpoints($Snapshot) {
    Assert-AuraDefaultRoleSnapshot $Snapshot
    if ($null -eq $Snapshot.endpoints -or $Snapshot.endpoints -isnot [System.Array] -or $Snapshot.endpoints.Count -gt 4096) {
        throw 'Missing or unbounded active endpoint inventory.'
    }
    $seen = [Collections.Generic.HashSet[string]]::new([StringComparer]::OrdinalIgnoreCase)
    foreach ($row in $Snapshot.endpoints) {
        if (!(Test-AuraRecoveryId $row.id) -or $row.flow -isnot [string] -or $row.flow -cnotin @('render','capture') -or !$seen.Add($row.id)) {
            throw 'Invalid or duplicate opaque endpoint inventory.'
        }
    }
    # Native inspector enumerates DEVICE_STATE_ACTIVE only. Activation/mix
    # support is unrelated to whether an endpoint can be a Windows default.
    return $Snapshot.endpoints
}
function Get-AuraRecoveryRole($Snapshot, [string]$Key, [int]$Role) {
    return @($Snapshot.$Key | Where-Object { $_.role -eq $Role })[0]
}
function Test-AuraRecoveryRoleEqual($A, $B) {
    return ($A.hresult -eq $B.hresult -and $A.id -ceq $B.id)
}
function Test-AuraRecoveryRolesExact($A, $B) {
    foreach ($key in @('defaultRenderRoles','defaultCaptureRoles')) {
        foreach ($role in 0..2) {
            if (!(Test-AuraRecoveryRoleEqual (Get-AuraRecoveryRole $A $key $role) (Get-AuraRecoveryRole $B $key $role))) { return $false }
        }
    }
    return $true
}
function Test-AuraRecoveryProtectedExact($A, $B) {
    if (!(Test-AuraRecoveryRoleEqual (Get-AuraRecoveryRole $A 'defaultRenderRoles' 2) (Get-AuraRecoveryRole $B 'defaultRenderRoles' 2))) { return $false }
    foreach ($role in 0..2) {
        if (!(Test-AuraRecoveryRoleEqual (Get-AuraRecoveryRole $A 'defaultCaptureRoles' $role) (Get-AuraRecoveryRole $B 'defaultCaptureRoles' $role))) { return $false }
    }
    return $true
}
function Get-AuraInstallOwnedRenderIds {
    param([Parameter(Mandatory=$true)]$Before, [Parameter(Mandatory=$true)]$After,
        [Parameter(Mandatory=$true)][string]$InstanceId, [Parameter(Mandatory=$true)]$Interfaces,
        [Parameter(Mandatory=$true)][hashtable]$Topologies)
    $ErrorActionPreference = 'Stop'
    $old = @(Get-AuraRecoveryEndpoints $Before); $new = @(Get-AuraRecoveryEndpoints $After)
    if (!(Test-AuraRecoveryId $InstanceId)) { throw 'No exact recorded owned root identity.' }
    if ($Interfaces.schema -isnot [string] -or $Interfaces.schema -cne 'aura-audio-interfaces-v1' -or $Interfaces.readOnly -isnot [bool] -or !$Interfaces.readOnly -or
        $Interfaces.streamsStarted -isnot [bool] -or $Interfaces.streamsStarted -or
        $Interfaces.configurationModified -isnot [bool] -or $Interfaces.configurationModified -or
        $Interfaces.requestedInstanceId -isnot [string] -or ![StringComparer]::OrdinalIgnoreCase.Equals($Interfaces.requestedInstanceId,$InstanceId) -or
        !(Test-AuraRecoveryInt32 $Interfaces.deviceSetError) -or $Interfaces.deviceSetError -ne 0 -or
        !(Test-AuraRecoveryInt32 $Interfaces.enumeratorHresult) -or $Interfaces.enumeratorHresult -ne 0 -or
        $Interfaces.enumerationComplete -isnot [bool] -or !$Interfaces.enumerationComplete -or
        !(Test-AuraRecoveryInt32 $Interfaces.enumerationError) -or $Interfaces.enumerationError -ne 259 -or
        !(Test-AuraRecoveryInt32 $Interfaces.failedInterfaceQueries) -or $Interfaces.failedInterfaceQueries -ne 0 -or
        !(Test-AuraRecoveryInt32 $Interfaces.matchedInterfaces) -or $Interfaces.matchedInterfaces -lt 1 -or $Interfaces.matchedInterfaces -gt 4096 -or
        $Interfaces.interfaces -isnot [System.Array] -or $Interfaces.interfaces.Count -ne $Interfaces.matchedInterfaces) {
        throw 'Incomplete owned-root audio interface proof.'
    }
    $paths = [Collections.Generic.HashSet[string]]::new([StringComparer]::OrdinalIgnoreCase)
    foreach ($row in $Interfaces.interfaces) {
        if ($row.instanceId -isnot [string] -or ![StringComparer]::OrdinalIgnoreCase.Equals($row.instanceId,$InstanceId) -or
            !(Test-AuraRecoveryId $row.devicePath) -or !$paths.Add($row.devicePath) -or
            !(Test-AuraRecoveryInt32 $row.flags) -or ($row.flags -band 1) -eq 0 -or ($row.flags -band (-bnot 3)) -ne 0 -or
            !(Test-AuraRecoveryInt32 $row.mmDeviceHresult)) { throw 'Ambiguous or inactive owned interface.' }
        # IMMDeviceEnumerator need not resolve a SetupAPI interface path. Its
        # canonical-device lookup is diagnostic, never a prefix/alias heuristic.
    }
    $oldIds = [Collections.Generic.HashSet[string]]::new([StringComparer]::Ordinal)
    $oldAliases = [Collections.Generic.HashSet[string]]::new([StringComparer]::OrdinalIgnoreCase)
    foreach ($row in $old) { $null = $oldIds.Add($row.id);$null = $oldAliases.Add($row.id) }
    $owned = [Collections.Generic.List[string]]::new()
    foreach ($row in $new) {
        if ($oldAliases.Contains($row.id) -and !$oldIds.Contains($row.id)) { throw 'Endpoint casing changed across inventories; ownership is ambiguous.' }
        if ($row.flow -cne 'render' -or $oldIds.Contains($row.id)) { continue }
        $keys = @($Topologies.Keys | Where-Object { $_ -is [string] -and $_ -ceq $row.id })
        if ($keys.Count -ne 1) { throw 'Missing exact new-render topology proof.' }
        $t = $Topologies[$keys[0]]
        if ($t.schema -isnot [string] -or $t.schema -cne 'aura-endpoint-topology-v1' -or $t.readOnly -isnot [bool] -or !$t.readOnly -or
            $t.streamsStarted -isnot [bool] -or $t.streamsStarted -or $t.topologyModified -isnot [bool] -or $t.topologyModified -or
            $t.querySucceeded -isnot [bool] -or !$t.querySucceeded -or $t.requestedEndpointId -isnot [string] -or $t.requestedEndpointId -cne $row.id -or
            !(Test-AuraRecoveryInt32 $t.canonicalEndpointId.hresult) -or $t.canonicalEndpointId.hresult -ne 0 -or !(Test-AuraRecoveryId $t.canonicalEndpointId.value) -or $t.canonicalEndpointId.value -cne $row.id -or
            !(Test-AuraRecoveryInt32 $t.apartmentHresult) -or $t.apartmentHresult -lt 0 -or
            !(Test-AuraRecoveryInt32 $t.deviceState) -or $t.deviceState -ne 1 -or $t.flow -isnot [string] -or $t.flow -cne 'render' -or
            !(Test-AuraRecoveryInt32 $t.connectorCount) -or $t.connectorCount -lt 1 -or $t.connectorCount -gt 32 -or
            $t.connectors -isnot [System.Array] -or $t.connectors.Count -ne $t.connectorCount) { throw 'Incomplete active render topology.' }
        foreach ($key in @('enumeratorHresult','getDeviceHresult','stateHresult','flowHresult','topologyActivationHresult','connectorCountHresult')) {
            if (!(Test-AuraRecoveryInt32 $t.$key) -or $t.$key -ne 0) { throw ('Failed topology proof field: '+$key) }
        }
        $indexes = @{}; $ownConnections = 0; $otherConnections = 0
        foreach ($connector in $t.connectors) {
            if (!(Test-AuraRecoveryInt32 $connector.index) -or $connector.index -lt 0 -or $connector.index -ge $t.connectorCount -or
                $indexes.ContainsKey([int]$connector.index) -or !(Test-AuraRecoveryInt32 $connector.connectorHresult) -or $connector.connectorHresult -ne 0 -or
                !(Test-AuraRecoveryInt32 $connector.connected.hresult) -or $connector.connected.hresult -ne 0 -or $connector.connected.value -isnot [bool]) {
                throw 'Incomplete or duplicate topology connector.'
            }
            $indexes[[int]$connector.index] = $true
            if (!$connector.connected.value) { continue }
            if (!(Test-AuraRecoveryInt32 $connector.connectedDeviceId.hresult) -or $connector.connectedDeviceId.hresult -ne 0 -or
                !(Test-AuraRecoveryId $connector.connectedDeviceId.value)) { throw 'Missing connected device identity.' }
            $proof = $connector.connectedInstance
            if ($proof.readOnly -isnot [bool] -or !$proof.readOnly -or
                !(Test-AuraRecoveryInt32 $proof.hresult) -or $proof.hresult -ne 0 -or
                !(Test-AuraRecoveryInt32 $proof.variantType) -or $proof.variantType -ne 31 -or
                $proof.deviceId -isnot [string] -or $proof.deviceId -cne $connector.connectedDeviceId.value -or
                !(Test-AuraRecoveryId $proof.instanceId)) { throw 'Missing typed connected-device instance proof.' }
            # The caller queries PKEY_Device_InstanceId on this exact opaque
            # connectedDeviceId, not on the endpoint (which can return VT_EMPTY).
            if ([StringComparer]::OrdinalIgnoreCase.Equals($proof.instanceId,$InstanceId)) { ++$ownConnections } else { ++$otherConnections }
        }
        if ($ownConnections -and $otherConnections) { throw 'Render endpoint spans owned and unrelated interfaces.' }
        if ($ownConnections) { $owned.Add($row.id) }
    }
    if (!$owned.Count) { throw 'No newly created render endpoint has exact owned-root topology proof.' }
    return $owned.ToArray()
}

function Restore-AuraInstallDefaultRoles {
    param([Parameter(Mandatory=$true)]$Before,
        [Parameter(Mandatory=$true)][AllowEmptyCollection()][string[]]$OwnedRenderIds,
        [Parameter(Mandatory=$true)][scriptblock]$Query,
        [Parameter(Mandatory=$true)][scriptblock]$Apply,
        [Parameter(Mandatory=$true)][scriptblock]$Record)
    $ErrorActionPreference = 'Stop'
    $result = [pscustomobject]@{restored=$false;reason='not-started';attempted=0;actions=@();before=$null;lastSnapshot=$null;error=$null}
    try {
        $baseline = Copy-AuraRecoverySnapshot $Before; $result.before = $baseline
        $null = @(Get-AuraRecoveryEndpoints $baseline)
        $original = @((Get-AuraRecoveryRole $baseline 'defaultRenderRoles' 0), (Get-AuraRecoveryRole $baseline 'defaultRenderRoles' 1))
        foreach ($role in 0..1) {
            if ($original[$role].hresult -ne 0 -or !(Test-AuraRecoveryId $original[$role].id) -or
                @($baseline.endpoints | Where-Object { $_.flow -ceq 'render' -and $_.id -ceq $original[$role].id }).Count -ne 1) {
                throw 'Original ordinary default is absent or not an active render endpoint.'
            }
        }
        $unique = [Collections.Generic.HashSet[string]]::new([StringComparer]::Ordinal)
        foreach ($id in $OwnedRenderIds) {
            if (!(Test-AuraRecoveryId $id) -or !$unique.Add($id) -or @($baseline.endpoints | Where-Object { [StringComparer]::OrdinalIgnoreCase.Equals($_.id,$id) }).Count) {
                throw 'Owned render identities must be unique and absent from the before inventory.'
            }
        }
    } catch { $result.reason='invalid-before-or-owned-identities';$result.error=$_.Exception.Message;return $result }
    # A single most-recent coupled identity per role, rather than an ever-growing
    # whitelist of historical defaults, preserves later external choices.
    $allowed = @(@($OwnedRenderIds), @($OwnedRenderIds))
    for ($pass=0; $pass -lt 3; ++$pass) {
        foreach ($role in 0..1) {
            try {
                $values = @(& $Query)
                if ($values.Count -ne 1) { throw 'Query must return one complete snapshot.' }
                $current = Copy-AuraRecoverySnapshot $values[0]; $result.lastSnapshot=$current
                $null = @(Get-AuraRecoveryEndpoints $current)
            } catch { $result.reason='query-failed';$result.error=$_.Exception.Message;return $result }
            if (!(Test-AuraRecoveryProtectedExact $baseline $current)) { $result.reason='protected-role-changed';return $result }
            $pair = @((Get-AuraRecoveryRole $current 'defaultRenderRoles' 0), (Get-AuraRecoveryRole $current 'defaultRenderRoles' 1))
            foreach ($i in 0..1) {
                if ($pair[$i].hresult -ne 0 -or ($pair[$i].id -cne $original[$i].id -and $pair[$i].id -cnotin $allowed[$i])) {
                    $result.reason='external-ordinary-choice';return $result
                }
                if (@($current.endpoints | Where-Object { $_.flow -ceq 'render' -and $_.id -ceq $original[$i].id }).Count -ne 1) {
                    $result.reason='original-endpoint-offline';return $result
                }
            }
            if ($pair[$role].id -ceq $original[$role].id) { continue }
            $intent = [pscustomobject]@{phase='intent';pass=$pass;role=$role;id=$original[$role].id;previousId=$pair[$role].id;snapshot=$current}
            $result.actions += $intent
            try { $null = & $Record $intent } catch { $result.reason='intent-record-failed';$result.error=$_.Exception.Message;return $result }
            ++$result.attempted; $returned=$false; $hr=$null; $applyError=$null
            try {
                $values = @(& $Apply $role $original[$role].id)
                if ($values.Count -ne 1 -or $values[0] -isnot [int]) { throw 'Apply must return one native Int32 HRESULT.' }
                $hr=$values[0];$returned=$true
            } catch { $applyError=$_.Exception.Message }
            $action = [pscustomobject]@{phase='result';pass=$pass;role=$role;id=$original[$role].id;previousId=$pair[$role].id;returned=$returned;hresult=$hr;error=$applyError}
            $result.actions += $action
            try { $null = & $Record $action } catch { $result.reason='result-record-failed';$result.error=$_.Exception.Message;return $result }
            if (!$returned -or $hr -ne 0) { $result.reason='write-failed';$result.error=$applyError;return $result }
            try {
                $values = @(& $Query)
                if ($values.Count -ne 1) { throw 'Query must return one complete post-write snapshot.' }
                $post = Copy-AuraRecoverySnapshot $values[0];$result.lastSnapshot=$post
                $null = @(Get-AuraRecoveryEndpoints $post)
            } catch { $result.reason='post-write-query-failed';$result.error=$_.Exception.Message;return $result }
            if (!(Test-AuraRecoveryProtectedExact $baseline $post)) { $result.reason='protected-role-changed';return $result }
            foreach ($i in 0..1) {
                $observed = Get-AuraRecoveryRole $post 'defaultRenderRoles' $i
                if ($pair[$i].id -cin $allowed[$i] -and $observed.hresult -eq 0 -and $observed.id -ceq $original[$role].id) {
                    $allowed[$i] = @($observed.id)
                }
                if ($observed.hresult -ne 0 -or ($observed.id -cne $original[$i].id -and $observed.id -cnotin $allowed[$i])) {
                    $result.reason='external-ordinary-choice';return $result
                }
            }
        }
        try {
            $values = @(& $Query)
            if ($values.Count -ne 1) { throw 'Query must return one complete final snapshot.' }
            $final = Copy-AuraRecoverySnapshot $values[0];$result.lastSnapshot=$final
            $null = @(Get-AuraRecoveryEndpoints $final)
        } catch { $result.reason='final-query-failed';$result.error=$_.Exception.Message;return $result }
        foreach ($i in 0..1) {
            if (@($final.endpoints | Where-Object { $_.flow -ceq 'render' -and $_.id -ceq $original[$i].id }).Count -ne 1) {
                $result.reason='original-endpoint-offline';return $result
            }
        }
        if (Test-AuraRecoveryRolesExact $baseline $final) { $result.restored=$true;$result.reason='six-roles-exact';return $result }
        if (!(Test-AuraRecoveryProtectedExact $baseline $final)) { $result.reason='protected-role-changed';return $result }
    }
    $result.reason='finite-pass-limit';return $result
}
