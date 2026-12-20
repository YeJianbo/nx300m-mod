param(
    [Parameter(Position=0)][Alias('CardPath')][string]$Card = 'H:\',
    [switch]$Apply,
    [switch]$Restore,
    [string]$Backup = ''
)
$ErrorActionPreference = 'Stop'
$script:PackageRoot = Split-Path -Parent $MyInvocation.MyCommand.Path
$script:CardRoot = $null

function Get-TextHash([byte[]]$Bytes) {
    $sha = [System.Security.Cryptography.SHA256]::Create()
    try { ([BitConverter]::ToString($sha.ComputeHash($Bytes))).Replace('-','').ToLowerInvariant() }
    finally { $sha.Dispose() }
}
function Get-FileHashHex([string]$Path) { Get-TextHash ([IO.File]::ReadAllBytes($Path)) }
function Test-CardPath([string]$Full, [string]$Rel) {
    if (-not $Full.StartsWith($script:CardRoot + '\', [StringComparison]::OrdinalIgnoreCase)) {
        throw "Path escapes card: $Rel"
    }
}
function Get-CardTarget([string]$Rel) {
    if ([string]::IsNullOrWhiteSpace($Rel) -or $Rel.StartsWith('/') -or $Rel.Contains('\') -or
        $Rel.Contains(':') -or (($Rel -split '/') -contains '..') -or (($Rel -split '/') -contains '.')) {
        throw "Unsafe path: $Rel"
    }
    if (-not ($Rel -eq 'autoexec.sh' -or $Rel.StartsWith('nx300m-mod/') -or $Rel.StartsWith('nx300m-lens-debug/'))) {
        throw "Unsupported path: $Rel"
    }
    $full = [IO.Path]::GetFullPath((Join-Path ($script:CardRoot + '\') ($Rel -replace '/','\')))
    Test-CardPath $full $Rel
    return $full
}
function Write-Atomic([string]$Path, [byte[]]$Bytes) {
    $dir = Split-Path -Parent $Path
    if (-not [IO.Directory]::Exists($dir)) { [void][IO.Directory]::CreateDirectory($dir) }
    $tmp = $Path + '.nx-next-' + [Guid]::NewGuid().ToString('N')
    $old = $Path + '.nx-old-' + [Guid]::NewGuid().ToString('N')
    try {
        [IO.File]::WriteAllBytes($tmp, $Bytes)
        if ((Get-FileHashHex $tmp) -ne (Get-TextHash $Bytes)) { throw "Temp readback differs: $Path" }
        if ([IO.File]::Exists($Path)) {
            try { [IO.File]::Replace($tmp, $Path, $null) }
            catch {
                [IO.File]::Move($Path, $old)
                try { [IO.File]::Move($tmp, $Path) }
                catch {
                    if (-not [IO.File]::Exists($Path)) {
                        [IO.File]::Move($old, $Path)
                    }
                    throw
                }
                if ([IO.File]::Exists($old)) { [IO.File]::Delete($old) }
            }
        } else { [IO.File]::Move($tmp, $Path) }
        if ((Get-FileHashHex $Path) -ne (Get-TextHash $Bytes)) { throw "Readback differs: $Path" }
    } finally {
        if ([IO.File]::Exists($tmp)) { [IO.File]::Delete($tmp) }
        if ([IO.File]::Exists($old) -and [IO.File]::Exists($Path)) { [IO.File]::Delete($old) }
    }
}
function Test-RuntimeEntry([string]$Entry) {
    if ([string]::IsNullOrEmpty($Entry) -or $Entry -notmatch '^[A-Za-z0-9._/-]+$') { return $false }
    $parts = $Entry.Split('/')
    if (($parts -contains '') -or ($parts -contains '.') -or ($parts -contains '..')) { return $false }
    if (@('DISABLED','NO_PANEL_SHORTCUT','TRACE_HTTP','RESTART_SERVICE','PREVIEW_QUICK_PANEL') -contains $Entry) { return $false }
    if ($parts[0] -eq '.state' -or $parts[0].StartsWith('.runtime-')) { return $false }
    return $true
}
function Get-Accepted($Record) {
    $accepted = @()
    if ($Record.PSObject.Properties['accepted']) { $accepted += @($Record.accepted) }
    if ($Record.PSObject.Properties['sha256']) { $accepted += [string]$Record.sha256 }
    return @($accepted | Where-Object { $null -ne $_ -and $_ -ne '' } | Select-Object -Unique)
}
function Prepare-Payloads($Manifest) {
    if ($null -eq $Manifest.files) { throw "Upgrade manifest has no files" }
    $payloads = @{}
    $records = @{}
    $planned = New-Object 'System.Collections.Generic.HashSet[string]'
    foreach ($prop in $Manifest.files.PSObject.Properties) {
        $rel = [string]$prop.Name
        $record = $prop.Value
        [void](Get-CardTarget $rel)
        $path = Join-Path $script:PackageRoot ('payload\' + ($rel -replace '/','\'))
        if (-not [IO.File]::Exists($path)) { throw "Payload missing: $rel" }
        $bytes = [IO.File]::ReadAllBytes($path)
        if ([int64]$record.bytes -ne $bytes.Length -or (Get-TextHash $bytes) -ne [string]$record.sha256) {
            throw "Payload checksum differs: $rel"
        }
        $payloads[$rel] = $bytes
        $records[$rel] = $record
        if ($rel.StartsWith('nx300m-mod/')) { [void]$planned.Add($rel.Substring(11)) }
    }
    $menuRel = 'nx300m-mod/bin/nxui.arm'
    if (-not $payloads.ContainsKey($menuRel)) { throw "Upgrade has no menu binary" }
    $menuPath = Get-CardTarget $menuRel
    if (-not [IO.File]::Exists($menuPath)) { throw "Card has no menu: $menuRel" }
    $menuHash = Get-FileHashHex $menuPath
    if (@($Manifest.accepted_menu_sha256) -notcontains $menuHash) { throw "Menu version is not accepted" }
    foreach ($rel in @($payloads.Keys)) {
        $target = Get-CardTarget $rel
        $exists = [IO.File]::Exists($target)
        if ([IO.Directory]::Exists($target)) { throw "Target is not a regular file: $rel" }
        if ($rel -eq 'nx300m-mod/RESTART_SERVICE') {
            if ($exists) {
                $text = [Text.Encoding]::ASCII.GetString([IO.File]::ReadAllBytes($target))
                if ($text -notmatch '^[0-9A-Za-z.-]{1,128}\r?\n$') { throw "Invalid restart marker" }
            }
            continue
        }
        if ($rel -eq 'nx300m-mod/runtime-files.list') { continue }
        $record = $records[$rel]
        if (-not $exists) {
            if ($rel -eq 'autoexec.sh') { throw "Missing startup file on card: $rel" }
            if (-not $record.allow_missing) { throw "Missing target file: $rel" }
            continue
        }
        $actual = Get-FileHashHex $target
        $accepted = Get-Accepted $record
        if ($accepted -notcontains $actual) { throw "Version mismatch: $rel" }
    }
    $runtimeRel = 'nx300m-mod/runtime-files.list'
    if ($payloads.ContainsKey($runtimeRel)) {
        $entries = New-Object 'System.Collections.Generic.HashSet[string]'
        foreach ($line in ([Text.Encoding]::ASCII.GetString($payloads[$runtimeRel]) -split "`n")) {
            $entry = $line.TrimEnd("`r")
            if ($entry -eq '') { continue }
            if (-not (Test-RuntimeEntry $entry)) { throw "Invalid payload runtime entry: $entry" }
            [void]$entries.Add($entry)
        }
        $runtimeTarget = Get-CardTarget $runtimeRel
        if ([IO.File]::Exists($runtimeTarget)) {
            foreach ($line in ([IO.File]::ReadAllText($runtimeTarget, [Text.Encoding]::ASCII) -split "`n")) {
                $entry = $line.TrimEnd("`r")
                if (-not (Test-RuntimeEntry $entry) -or $entries.Contains($entry)) { continue }
                if ($planned.Contains($entry) -or [IO.File]::Exists((Get-CardTarget ('nx300m-mod/' + $entry)))) {
                    [void]$entries.Add($entry)
                }
            }
        }
        $sorted = [string[]]@($entries)
        [Array]::Sort($sorted, [StringComparer]::Ordinal)
        foreach ($entry in $sorted) {
            if ($planned.Contains($entry)) { continue }
            if (-not [IO.File]::Exists((Get-CardTarget ('nx300m-mod/' + $entry)))) {
                throw "Runtime entry missing after update: $entry"
            }
        }
        $payloads[$runtimeRel] = [Text.Encoding]::ASCII.GetBytes((($sorted -join "`n") + "`n"))
    }
    $restartRel = 'nx300m-mod/RESTART_SERVICE'
    if ($payloads.ContainsKey($restartRel)) {
        $payloads[$restartRel] = [Text.Encoding]::ASCII.GetBytes('gui-update-' + [Guid]::NewGuid().ToString('N') + "`n")
    }
    return @{ Payloads = $payloads; Records = $records }
}
function Invoke-Apply([hashtable]$Payloads) {
    $backupRoot = [IO.Path]::GetFullPath((Join-Path $script:PackageRoot 'backups'))
    if ($backupRoot -eq $script:CardRoot -or $backupRoot.StartsWith($script:CardRoot + '\', [StringComparison]::OrdinalIgnoreCase)) {
        throw '请将升级包解压到电脑，备份不能放在目标卡上。'
    }
    $backup = Join-Path $backupRoot ((Get-Date -Format 'yyyyMMdd-HHmmss') + '-' +
        [Guid]::NewGuid().ToString('N').Substring(0,6))
    $backupFull = [IO.Path]::GetFullPath($backup)
    [void][IO.Directory]::CreateDirectory((Join-Path $backupFull 'before'))
    $filesInfo = [ordered]@{}
    foreach ($rel in $Payloads.Keys) {
        $target = Get-CardTarget $rel
        $old = $null
        if ([IO.File]::Exists($target)) { $old = [IO.File]::ReadAllBytes($target) }
        if ($null -ne $old) {
            $before = Join-Path $backupFull ('before\' + ($rel -replace '/','\'))
            Write-Atomic $before $old
        }
        $filesInfo[$rel] = [ordered]@{
            before_sha256 = if ($null -eq $old) { $null } else { Get-TextHash $old }
            installed_sha256 = Get-TextHash $Payloads[$rel]
        }
    }
    $json = (@{ files = $filesInfo } | ConvertTo-Json -Depth 8)
    Write-Atomic (Join-Path $backupFull 'backup.json') ([Text.Encoding]::UTF8.GetBytes($json))
    $restartRel = 'nx300m-mod/RESTART_SERVICE'
    $ordered = @($Payloads.Keys | Where-Object {
        $_ -notin @('autoexec.sh','nx300m-mod/runtime-files.list',$restartRel)
    } | Sort-Object)
    if ($Payloads.ContainsKey('nx300m-mod/runtime-files.list')) { $ordered += 'nx300m-mod/runtime-files.list' }
    if ($Payloads.ContainsKey('autoexec.sh')) { $ordered += 'autoexec.sh' }
    if ($Payloads.ContainsKey($restartRel)) { $ordered += $restartRel }
    $written = New-Object 'System.Collections.Generic.List[string]'
    try {
        foreach ($rel in $ordered) {
            $written.Add($rel)
            Write-Atomic (Get-CardTarget $rel) $Payloads[$rel]
        }
        foreach ($rel in $ordered) {
            if ((Get-FileHashHex (Get-CardTarget $rel)) -ne (Get-TextHash $Payloads[$rel])) {
                throw "Readback differs: $rel"
            }
        }
        $runtimeRel = 'nx300m-mod/runtime-files.list'
        if ($Payloads.ContainsKey($runtimeRel)) {
            $runtimeTarget = Get-CardTarget $runtimeRel
            foreach ($line in ([IO.File]::ReadAllText($runtimeTarget, [Text.Encoding]::ASCII) -split "`n")) {
                $entry = $line.TrimEnd("`r")
                if ($entry -eq '') { continue }
                if (-not (Test-RuntimeEntry $entry)) { throw "Written runtime list invalid: $entry" }
                $path = Get-CardTarget ('nx300m-mod/' + $entry)
                if (-not [IO.File]::Exists($path)) { throw "Written runtime missing: $entry" }
            }
        }
    } catch {
        $applyError = $_.Exception.Message
        $rollbackError = $null
        try {
            for ($i = $written.Count - 1; $i -ge 0; $i--) {
                $rel = $written[$i]
                $target = Get-CardTarget $rel
                if ($null -eq $filesInfo[$rel].before_sha256) {
                    if ([IO.File]::Exists($target)) { [IO.File]::Delete($target) }
                } else {
                    $before = Join-Path $backupFull ('before\' + ($rel -replace '/','\'))
                    Write-Atomic $target ([IO.File]::ReadAllBytes($before))
                }
            }
        } catch { $rollbackError = $_.Exception.Message }
        if ($rollbackError) { throw "$applyError; backup=$backupFull; rollback failed: $rollbackError" }
        throw "$applyError; rolled back; backup=$backupFull"
    }
    return $backupFull
}
function Invoke-Restore([string]$BackupArg) {
    $backupRoot = [IO.Path]::GetFullPath((Join-Path $script:PackageRoot 'backups'))
    if ($backupRoot -eq $script:CardRoot -or $backupRoot.StartsWith($script:CardRoot + '\', [StringComparison]::OrdinalIgnoreCase)) {
        throw '备份目录不能在目标卡上。'
    }
    if ([string]::IsNullOrEmpty($BackupArg)) {
        $latest = Get-ChildItem -LiteralPath $backupRoot -Directory -ErrorAction SilentlyContinue |
            Where-Object { Test-Path -LiteralPath (Join-Path $_.FullName 'backup.json') } |
            Sort-Object Name | Select-Object -Last 1
        if (-not $latest) { throw "No upgrade backup found" }
        $full = $latest.FullName
    } else { $full = [IO.Path]::GetFullPath($BackupArg) }
    if (-not $full.StartsWith($backupRoot + '\', [StringComparison]::OrdinalIgnoreCase) -or
        -not [IO.File]::Exists((Join-Path $full 'backup.json'))) {
        throw "Invalid backup directory: $full"
    }
    $info = Get-Content -LiteralPath (Join-Path $full 'backup.json') -Raw -Encoding UTF8 | ConvertFrom-Json
    $writes = @{}
    $previous = @{}
    foreach ($prop in $info.files.PSObject.Properties) {
        $rel = [string]$prop.Name
        $record = $prop.Value
        $target = Get-CardTarget $rel
        $actual = if ([IO.File]::Exists($target)) { Get-FileHashHex $target } else { $null }
        if ($actual -ne [string]$record.installed_sha256) {
            if (-not ($null -eq $actual -and $null -eq $record.before_sha256)) {
                throw "File changed after update: $rel"
            }
        }
        $previous[$rel] = if ([IO.File]::Exists($target)) { [IO.File]::ReadAllBytes($target) } else { $null }
        if ($null -eq $record.before_sha256) { $writes[$rel] = $null }
        else {
            $before = Join-Path $full ('before\' + ($rel -replace '/','\'))
            $bytes = [IO.File]::ReadAllBytes($before)
            if ((Get-TextHash $bytes) -ne [string]$record.before_sha256) { throw "Backup checksum differs: $rel" }
            $writes[$rel] = $bytes
        }
    }
    $restartRel = 'nx300m-mod/RESTART_SERVICE'
    if (-not $previous.ContainsKey($restartRel)) {
        $restartTarget = Get-CardTarget $restartRel
        $previous[$restartRel] = if ([IO.File]::Exists($restartTarget)) { [IO.File]::ReadAllBytes($restartTarget) } else { $null }
    }
    $ordered = @($writes.Keys | Where-Object {
        $_ -notin @('autoexec.sh','nx300m-mod/runtime-files.list',$restartRel)
    } | Sort-Object)
    if ($writes.ContainsKey('nx300m-mod/runtime-files.list')) { $ordered += 'nx300m-mod/runtime-files.list' }
    if ($writes.ContainsKey('autoexec.sh')) { $ordered += 'autoexec.sh' }
    $written = New-Object 'System.Collections.Generic.List[string]'
    try {
        foreach ($rel in $ordered) {
            $target = Get-CardTarget $rel
            $written.Add($rel)
            if ($null -eq $writes[$rel]) {
                if ([IO.File]::Exists($target)) { [IO.File]::Delete($target) }
            } else { Write-Atomic $target $writes[$rel] }
        }
        $written.Add($restartRel)
        Write-Atomic (Get-CardTarget $restartRel) ([Text.Encoding]::ASCII.GetBytes(
            'rollback-' + [Guid]::NewGuid().ToString('N') + "`n"))
    } catch {
        $restoreError = $_.Exception.Message
        $rollbackError = $null
        try {
            for ($i = $written.Count - 1; $i -ge 0; $i--) {
                $rel = $written[$i]
                $target = Get-CardTarget $rel
                $old = $previous[$rel]
                if ($null -eq $old) {
                    if ([IO.File]::Exists($target)) { [IO.File]::Delete($target) }
                } else { Write-Atomic $target $old }
            }
        } catch { $rollbackError = $_.Exception.Message }
        if ($rollbackError) { throw "$restoreError; backup=$full; rollback failed: $rollbackError" }
        throw "$restoreError; restore rolled back; backup=$full"
    }
    return $full
}

try {
    $cardArg = $Card.TrimEnd('\','/')
    if ([string]::IsNullOrEmpty($cardArg)) { throw "Invalid card path" }
    if ($cardArg -match '^[A-Za-z]:$') { $resolvedCard = $cardArg + '\' }
    else { $resolvedCard = (Resolve-Path -LiteralPath $cardArg).Path.TrimEnd('\','/') }
    if (-not [IO.Directory]::Exists($resolvedCard)) { throw "Card path not found: $Card" }
    $script:CardRoot = $resolvedCard.TrimEnd('\','/')
    if ($script:CardRoot.Length -ne 2 -and -not (Test-Path -LiteralPath $script:CardRoot -PathType Container)) {
        throw "Card path is not a directory: $Card"
    }
    if ($Restore) {
        $restored = Invoke-Restore $Backup
        Write-Host "恢复完成，已回读：$restored"
        exit 0
    }
    $manifestPath = Join-Path $script:PackageRoot 'manifest.json'
    $manifest = Get-Content -LiteralPath $manifestPath -Raw -Encoding UTF8 | ConvertFrom-Json
    if ($manifest.kind -ne 'nx300m-checked-card-runtime' -or [int]$manifest.schema -ne 1) {
        throw "Unsupported upgrade manifest"
    }
    $prepared = Prepare-Payloads $manifest
    if (-not $Apply) {
        Write-Host "检查通过，未写卡。确认相机已关机，再加 -Apply 执行。"
        exit 0
    }
    $backupPath = Invoke-Apply $prepared.Payloads
    Write-Host "写入及回读通过。备份：$backupPath"
    exit 0
} catch {
    Write-Error $_.Exception.Message
    exit 1
}
