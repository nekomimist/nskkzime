#Requires -Version 7.0
$ErrorActionPreference = 'Stop'
$scriptPath = Join-Path $PSScriptRoot '../scripts/summarize-input-scope.ps1'
$root = Join-Path $PWD ('input-scope-summary-' + [guid]::NewGuid().ToString('N'))
New-Item -ItemType Directory -Path $root | Out-Null
$file = Join-Path $root 'nskkzime-tsf-test.jsonl'
$row = @{
    format = 'nskkzime-tsf-diagnostics'; version = 1; event = 'input_scope'; app = 'WINWORD.EXE'
    utc = '2026-12-01T12:00:00.000Z'; seq = 1; call = 13; request = 8; session = 12
    purpose = 'learning'; timing = 'before_commit'; range_kind = 'composition'
    step = 'get_value'; hr = '0x00000001'; result_known = $true; get_value_hr = '0x00000001'
    permission = 'unavailable'; variant_type = 'VT_EMPTY'; scopes = $null
}
try {
    '{"event":"key_down"}' | Set-Content -LiteralPath $file
    foreach ($seq in 2, 1, 3, 4) {
        $row.seq = $seq
        if ($seq -eq 3) {
            $row.range_kind = 'selection'; $row.permission = 'allowed'; $row.step = 'get_input_scopes'
            $row.scopes = @(0, 57); $row.scope_count = 2; $row.hr = $row.get_value_hr = '0x00000000'
            $row.variant_type = 'VT_UNKNOWN'
        }
        if ($seq -eq 4) { $row.app = 'OUTLOOK.EXE'; $row.utc = '2026-12-01T12:01:00Z' }
        $row | ConvertTo-Json -Compress | Add-Content -LiteralPath $file
    }
    $writer = [IO.File]::Open($file, 'Open', 'Write', 'Read')
    try { $grouped = @(& $scriptPath $root -App winword.exe) } finally { $writer.Dispose() }
    if ($grouped.Count -ne 2 -or ($grouped | Where-Object Range -eq 'composition').Count -ne 2 -or
        ($grouped | Where-Object Range -eq 'selection').Scopes -ne 'IS_DEFAULT,IS_TEXT') { throw 'Wrong scope groups' }
    $detail = @(& $scriptPath $root -Detail -From '2026-12-01T21:00:00+09:00' -Until '2026-12-01T21:01:00+09:00')
    if ($detail.Count -ne 3 -or $detail[0].Seq -ne 1 -or $detail[0].GetValue -ne '0x00000001' -or
        $detail[0].Request -ne 8 -or $detail[2].ScopeCount -ne 2) { throw 'Wrong interval or detail' }
} finally {
    Remove-Item -LiteralPath $file -ErrorAction SilentlyContinue
    Remove-Item -LiteralPath $root
}
