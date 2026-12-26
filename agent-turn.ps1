param(
    [Parameter(Mandatory)][ValidateSet('claim','release')][string]$Action,
    [Parameter(Mandatory)][ValidateSet('Codex','Antigravity')][string]$Agent,
    [Parameter(Mandatory)][string]$Value
)
$ErrorActionPreference = 'Stop'
if ($Value -match '[\r\n]' -or !$Value.Trim()) { throw 'Expected a single line task or token.' }
$path = Join-Path $PSScriptRoot 'AGENT_STATUS.md'
$utf8 = [Text.UTF8Encoding]::new($false, $true)
# Serialize the entire read/check/write operation across processes.
$file = [IO.File]::Open($path, 'Open', 'ReadWrite', 'None')
try {
    $reader = [IO.StreamReader]::new($file, $utf8, $true, 1024, $true)
    try { $body = $reader.ReadToEnd() } finally { $reader.Dispose() }
    $pattern = '(?m)^Owner = (FREE|Codex|Antigravity)\r?\nToken = (-|[a-f0-9]{32})\r?\nSinceUTC = [^\r\n]+\r?\nTask = [^\r\n]+\r?\nLast release = ([^\r\n]+)'
    $fields = [regex]::Matches($body, $pattern)
    if ($fields.Count -ne 1 -or [regex]::Matches($body, '(?m)^Owner = ').Count -ne 1) {
        throw 'Invalid status. Stop and verify ownership.'
    }
    $match = $fields[0]
    $owner = $match.Groups[1].Value
    $token = $match.Groups[2].Value
    $last = $match.Groups[3].Value
    $now = [DateTime]::UtcNow.ToString('yyyy-MM-ddTHH:mm:ssZ')
    if ($Action -eq 'claim') {
        if ($owner -ne 'FREE' -or $token -ne '-') { throw "Busy. Owner is $owner. No changes made." }
        $token = [guid]::NewGuid().ToString('N')
        $lines = "Owner = $Agent","Token = $token","SinceUTC = $now","Task = $Value","Last release = $last"
        $result = "CLAIMED $Agent $token"
    } else {
        if ($owner -ne $Agent -or $token -eq '-' -or $token -cne $Value) { throw 'Wrong owner or token. No changes made.' }
        $lines = 'Owner = FREE','Token = -','SinceUTC = -','Task = -',"Last release = $Agent at $now"
        $result = 'FREE'
    }
    $bytes = $utf8.GetBytes($body.Replace($match.Value, ($lines -join [Environment]::NewLine)))
    $file.Position = 0
    $file.Write($bytes, 0, $bytes.Length)
    $file.SetLength($bytes.Length)
    $file.Flush($true)
} finally { $file.Dispose() }
Write-Output $result
