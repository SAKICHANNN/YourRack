# Read-only functions. Package candidates are evidence, never deletion ownership.
function Read-AuraDriverStoreXml {
    param([string]$XmlPath, [string]$InfDirectory, [string[]]$KnownPublishedNames = @())
    $result = [ordered]@{complete=$false;packageCount=0;candidates=@();errors=@();publishedInfHashes=@();sourceSha256=$null}
    try {
        $xmlFile = Get-Item -LiteralPath $XmlPath -ErrorAction Stop
        if ($xmlFile.Length -gt 16MB) { throw 'Driver-store XML exceeds the bounded inventory limit.' }
        $result.sourceSha256 = (Get-FileHash -LiteralPath $XmlPath -Algorithm SHA256).Hash
        $settings = New-Object System.Xml.XmlReaderSettings
        $settings.DtdProcessing = [System.Xml.DtdProcessing]::Prohibit
        $settings.XmlResolver = $null
        $settings.MaxCharactersInDocument = 16MB
        $reader = [System.Xml.XmlReader]::Create($XmlPath, $settings)
        try {
            $document = New-Object System.Xml.XmlDocument
            $document.XmlResolver = $null
            $document.Load($reader)
        } finally { $reader.Dispose() }
        $element = $document.DocumentElement
        if ($element.Name -ne 'PnpUtil' -or $element.NamespaceURI -ne '' -or $element.GetAttribute('Command') -notmatch '(?i)(^|\s)/enum-drivers(\s|$)') { throw 'Unexpected driver-store XML root, namespace or command.' }
        foreach ($child in $element.ChildNodes) {
            if ($child.NodeType -eq [System.Xml.XmlNodeType]::Element -and ($child.Name -ne 'Driver' -or $child.NamespaceURI -ne '')) { throw 'Unexpected driver-store XML result element or namespace.' }
        }
        $seen = @{}
        foreach ($driver in $document.SelectNodes('/PnpUtil/Driver')) {
            $published = $driver.GetAttribute('DriverName')
            if ($published -notmatch '(?i)^oem[0-9]+\.inf$' -or $seen.ContainsKey($published)) { throw 'Missing, duplicate or unsafe published INF identity.' }
            $seen[$published] = $true; $result.packageCount++
            $original = $driver.SelectSingleNode('OriginalName')
            if (!$original -or !$original.InnerText) { throw 'Driver-store row has no original INF identity.' }
            $path = Join-Path $InfDirectory $published
            try {
                $info = Get-Item -LiteralPath $path -ErrorAction Stop
                # Real graphics-driver INFs on the development host exceed 1 MiB.
                # Keep a finite 8 MiB per-file bound; larger inputs stay incomplete.
                if ($info.Length -gt 8MB -or ($info.Attributes -band [IO.FileAttributes]::ReparsePoint)) { throw 'Published INF is oversized or a reparse point.' }
                $before = (Get-FileHash -LiteralPath $path -Algorithm SHA256).Hash
                $stream = [IO.File]::Open($path, [IO.FileMode]::Open, [IO.FileAccess]::Read, [IO.FileShare]::Read)
                try {
                    if ($stream.Length -gt 8MB) { throw 'Published INF grew past the bounded inventory limit.' }
                    $textReader = New-Object System.IO.StreamReader($stream)
                    try {
                        $text = $textReader.ReadToEnd()
                        if ((Get-FileHash -LiteralPath $path -Algorithm SHA256).Hash -ine $before) { throw 'Published INF changed during inspection.' }
                    } finally { $textReader.Dispose() }
                } finally { $stream.Dispose() }
                $result.publishedInfHashes += @{name=$published;sha256=$before}
                $reasons = @()
                if ($original.InnerText -ieq 'AURAVirtualAudio.inf') { $reasons += 'original-inf-name' }
                # Literal token anywhere also catches [Strings] substitutions.
                # It is intentionally a candidate match, not an INF semantic parser.
                if ($text -match '(?i)(?<![A-Za-z0-9_])Root\\AURA_VIRTUAL_AUDIO(?![A-Za-z0-9_])') { $reasons += 'hardware-id-token' }
                if ($KnownPublishedNames -icontains $published) { $reasons += 'matching-node-driver-inf' }
                if ($reasons.Count) {
                    $devices = @($driver.SelectNodes('Devices/Device') | ForEach-Object { $_.GetAttribute('InstanceId') })
                    $result.candidates += @{publishedInf=$published;originalInf=$original.InnerText;reasons=$reasons;
                        provider=$driver.SelectSingleNode('ProviderName').InnerText;version=$driver.SelectSingleNode('DriverVersion').InnerText;
                        deviceInstanceIds=$devices;infSha256=$before;ownershipVerified=$false;upgradeBackupComplete=$false}
                }
            } catch { $result.errors += @{publishedInf=$published;error=$_.Exception.Message} }
        }
        foreach ($name in $KnownPublishedNames) { if (!$seen.ContainsKey($name)) { $result.errors += @{publishedInf=$name;error='Matching node INF is absent from driver-store enumeration.'} } }
        if ((Get-FileHash -LiteralPath $XmlPath -Algorithm SHA256).Hash -ine $result.sourceSha256) { throw 'Driver-store XML changed during inspection.' }
        $result.complete = $result.errors.Count -eq 0
    } catch { $result.errors += @{error=$_.Exception.Message} }
    return [pscustomobject]$result
}
function Get-AuraDriverStoreInventory {
    param([string]$Directory, [string[]]$KnownPublishedNames = @())
    $xmlPath = Join-Path $Directory 'driver-store.xml'
    if (Test-Path -LiteralPath $xmlPath) { throw 'Use a fresh driver-store evidence file.' }
    $tool = Join-Path ([Environment]::GetFolderPath('System')) 'pnputil.exe'
    & $tool /enum-drivers /files /devices /format xml /output-file $xmlPath *> (Join-Path $Directory 'driver-store-query.log')
    $queryExit = $LASTEXITCODE
    if ($queryExit -eq 0 -and (Test-Path -LiteralPath $xmlPath -PathType Leaf)) {
        $result = Read-AuraDriverStoreXml -XmlPath $xmlPath -InfDirectory (Join-Path $env:windir 'INF') -KnownPublishedNames $KnownPublishedNames
    } else {
        $result = [pscustomobject]@{complete=$false;packageCount=0;candidates=@();errors=@(@{error='Structured driver-store enumeration unavailable or failed.'});publishedInfHashes=@();sourceSha256=$null}
    }
    $result | Add-Member -NotePropertyName queryExitCode -NotePropertyValue $queryExit
    $result | Add-Member -NotePropertyName observationLimit -NotePropertyValue 'Read-only point-in-time third-party package observation; not an atomic PnP snapshot, ownership, signing, backup or rollback proof.'
    return $result
}
