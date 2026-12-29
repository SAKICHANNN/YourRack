# Filesystem-only deployment path checks. Loading this helper performs no I/O.
# A declared transaction root is a location boundary, never installation approval
# or proof of transaction ownership. These checks do not make path races atomic.
function Get-AuraRegularTransactionDirectory {
    param([Parameter(Mandatory=$true)][string]$Path)
    $item = Get-Item -LiteralPath $Path -Force -ErrorAction Stop
    if ($item.PSProvider.Name -ne 'FileSystem' -or !$item.PSIsContainer) { throw 'Require an existing filesystem directory.' }
    for ($ancestor=$item.FullName; $ancestor; $ancestor=[IO.Path]::GetDirectoryName($ancestor)) {
        $current = Get-Item -LiteralPath $ancestor -Force -ErrorAction Stop
        if ($current.Attributes -band [IO.FileAttributes]::ReparsePoint) { throw 'Reparse transaction ancestry is not accepted.' }
    }
    return $item.FullName.TrimEnd([IO.Path]::DirectorySeparatorChar,[IO.Path]::AltDirectorySeparatorChar)
}

function Get-AuraTransactionRoot {
    param([string]$TransactionRoot = '', [Parameter(Mandatory=$true)][string]$WorkspaceRoot)
    $candidate = if ($TransactionRoot -eq '') { Join-Path $WorkspaceRoot 'artifacts' } else { $TransactionRoot }
    if ([string]::IsNullOrWhiteSpace($candidate) -or ![IO.Path]::IsPathRooted($candidate) -or
        [IO.Path]::GetPathRoot($candidate).Length -lt 3) { throw 'TransactionRoot requires an absolute existing directory.' }
    $full = [IO.Path]::GetFullPath($ExecutionContext.SessionState.Path.GetUnresolvedProviderPathFromPSPath($candidate))
    if ($full.TrimEnd([IO.Path]::DirectorySeparatorChar,[IO.Path]::AltDirectorySeparatorChar) -eq
        [IO.Path]::GetPathRoot($full).TrimEnd([IO.Path]::DirectorySeparatorChar,[IO.Path]::AltDirectorySeparatorChar)) { throw 'TransactionRoot must be a dedicated directory, not a filesystem root.' }
    return Get-AuraRegularTransactionDirectory $full
}

function Get-AuraFreshTransactionOutput {
    param([Parameter(Mandatory=$true)][string]$OutputDirectory, [Parameter(Mandatory=$true)][string]$TransactionRoot)
    $rootPath = Get-AuraRegularTransactionDirectory $TransactionRoot
    $outPath = [IO.Path]::GetFullPath($ExecutionContext.SessionState.Path.GetUnresolvedProviderPathFromPSPath($OutputDirectory)).TrimEnd([IO.Path]::DirectorySeparatorChar,[IO.Path]::AltDirectorySeparatorChar)
    if (!$outPath.StartsWith($rootPath + [IO.Path]::DirectorySeparatorChar,[StringComparison]::OrdinalIgnoreCase) -or
        (Test-Path -LiteralPath $outPath -ErrorAction Stop)) { throw 'Use a fresh child directory of the selected transaction root.' }
    $null = Get-AuraRegularTransactionDirectory ([IO.Path]::GetDirectoryName($outPath))
    return $outPath
}
