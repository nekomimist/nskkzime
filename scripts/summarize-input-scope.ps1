#Requires -Version 7.0
[CmdletBinding()]
param(
    [Parameter(Mandatory, Position = 0)][string]$Directory,
    [string[]]$App,
    [DateTimeOffset]$From = [DateTimeOffset]::MinValue,
    [DateTimeOffset]$Until = [DateTimeOffset]::MaxValue,
    [switch]$Detail
)
$ErrorActionPreference = 'Stop'
if ($From -ge $Until) { throw 'From must precede Until.' }

# Keep unrecognized InputScope enum values numeric. No text fields are needed.
$names = @{
    0 = 'IS_DEFAULT'; 31 = 'IS_PASSWORD'; 57 = 'IS_TEXT'; 61 = 'IS_PRIVATE'
    63 = 'IS_NUMERIC_PASSWORD'; 64 = 'IS_NUMERIC_PIN'
    65 = 'IS_ALPHANUMERIC_PIN'; 66 = 'IS_ALPHANUMERIC_PIN_SET'
}
function Read-InputScopeEvent {
    $invalid = 0
    $dropped = $false
    foreach ($file in Get-ChildItem -LiteralPath $Directory -Filter 'nskkzime-tsf-*.jsonl' -File) {
        # The writer keeps the current file open until rollover or shutdown.
        $stream = [IO.File]::Open($file.FullName, 'Open', 'Read', 'ReadWrite')
        $reader = [IO.StreamReader]::new($stream)
        try {
            while ($null -ne ($line = $reader.ReadLine())) {
                if ($line -notmatch '"event"\s*:\s*"input_scope"') { continue }
                try {
                    $row = ConvertFrom-Json -InputObject $line -AsHashtable
                    if ($row.format -ne 'nskkzime-tsf-diagnostics' -or $row.version -ne 1 -or $row.event -ne 'input_scope') { continue }
                    if ($App -and $row.app -notin $App) { continue }
                    $time = [DateTimeOffset]$row.utc
                    if ($time -lt $From -or $time -ge $Until) { continue }
                    if ($row.dropped -gt 0) { $dropped = $true }
                    $scopes = foreach ($id in $row.scopes) {
                        if ($names.ContainsKey([int]$id)) { $names[[int]$id] } else { $id }
                    }
                    [pscustomobject]@{
                        App = $row.app
                        Purpose = $row.purpose
                        Timing = $row.timing
                        Range = $row.range_kind
                        Segment = $row.segment
                        Step = $row.step
                        HR = if ($row.result_known) { $row.hr }
                        Variant = $row.variant_type
                        Scopes = $scopes -join ','
                        ScopeCount = $row.scope_count
                        Permission = $row.permission
                        Probes = $row.probes_enabled
                        UTC = $time.ToUniversalTime()
                        PID = $row.pid
                        TID = $row.tid
                        Seq = $row.seq
                        Call = $row.call
                        Request = $row.request
                        Session = $row.session
                        Context = $row.context
                        Composition = $row.composition
                        GetAppProperty = $row.get_app_property_hr
                        GetValue = $row.get_value_hr
                        QueryInterface = $row.query_interface_hr
                        GetInputScopes = $row.get_input_scopes_hr
                    }
                } catch { ++$invalid }
            }
        } finally { $reader.Dispose() }
    }
    if ($invalid) { Write-Warning "Skipped $invalid malformed input_scope records." }
    if ($dropped) { Write-Warning 'TSF reported dropped records. Capture a shorter run to verify completeness.' }
}

$fields = 'App', 'Purpose', 'Timing', 'Range', 'Segment', 'Step', 'HR', 'Variant', 'Scopes', 'ScopeCount', 'Permission', 'Probes'
if ($Detail) {
    Read-InputScopeEvent | Sort-Object UTC, PID, TID, Seq
} else {
    Read-InputScopeEvent | Group-Object -Property $fields | ForEach-Object {
        $summary = $_.Group[0] | Select-Object -Property $fields
        $summary | Add-Member -NotePropertyName Count -NotePropertyValue $_.Count -PassThru
    }
}
