# Runs a list of tool calls against the MCP server of a running Bambu Studio and
# saves every picture a call returns. The token is read from the configuration
# file of the running application and is never printed.
#
# Usage:
#   powershell -ExecutionPolicy Bypass -File run_steps.ps1 -Steps <file> [-Model <file or folder>]
#
# The steps file holds one call per line, three fields separated by a tab or by
# " | ":  label | tool | arguments as JSON
# Empty lines and lines starting with # are skipped. In the arguments, $WORK is
# replaced by the folder the pictures are written to ("live-check" inside the
# first folder the server may use) and $MODEL by the model copied there.
#
# With -Model, a model file (.stl, .step, .stp, .obj, .3mf), or the first one in
# the given folder, is copied to that folder first.
param([Parameter(Mandatory = $true)][string]$Steps, [string]$Model = '', [switch]$Show)

$ErrorActionPreference = 'Stop'

# Several copies may be running (for example the official application next to
# this one): use the first one whose configuration file holds an MCP token.
$processes = @(Get-Process bambu-studio -ErrorAction SilentlyContinue)
if ($processes.Count -eq 0) { Write-Host 'Bambu Studio is not running.'; exit 1 }

$token = ''
$port = ''
foreach ($process in $processes) {
    if (-not $process.Path) { continue }
    $configFile = Join-Path (Split-Path $process.Path) 'configuration\BambuStudio.conf'
    if (-not (Test-Path $configFile)) { $configFile = Join-Path $env:APPDATA 'BambuStudio\BambuStudio.conf' }
    if (-not (Test-Path $configFile)) { continue }
    $text = Get-Content $configFile -Raw
    $token = [regex]::Match($text, '"mcp_server_token"\s*:\s*"([0-9a-f]+)"').Groups[1].Value
    if ($token) {
        $port = [regex]::Match($text, '"mcp_server_port"\s*:\s*"?(\d+)').Groups[1].Value
        break
    }
}
if (-not $port) { $port = '17381' }
if (-not $token) { Write-Host 'No running Bambu Studio has an MCP token in its configuration file: switch the server on in Preferences.'; exit 1 }

$uri = "http://127.0.0.1:$port/mcp"
$headers = @{ Authorization = "Bearer $token" }
$script:failed = 0
$script:id = 0

# $arguments is JSON text, sent as it is.
function Invoke-Raw([string]$name, [string]$arguments) {
    $script:id++
    $body = '{"jsonrpc":"2.0","id":' + $script:id + ',"method":"tools/call","params":{"name":"' + $name + '","arguments":' + $arguments + '}}'
    $bytes = [System.Text.Encoding]::UTF8.GetBytes($body)
    $answer = Invoke-RestMethod -Method Post -Uri $uri -Headers $headers -ContentType 'application/json; charset=utf-8' -Body $bytes -TimeoutSec 600
    if ($answer.error) { throw $answer.error.message }
    if ($answer.result.isError) { throw $answer.result.content[0].text }
    return $answer.result
}

function Wait-Idle {
    $deadline = (Get-Date).AddSeconds(180)
    while ((Get-Date) -lt $deadline) {
        Start-Sleep -Milliseconds 400
        $busy = (Invoke-Raw 'app_status' '{}').structuredContent.busy
        if (-not ($busy.slicing -or $busy.job -or $busy.arranging -or $busy.loading)) { return }
    }
}

function Json-Text([string]$text) { return ($text -replace '\\', '\\' -replace '"', '\"') }

if (-not (Test-Path $Steps)) { Write-Host 'The steps file does not exist.'; exit 1 }

$folders = @((Invoke-Raw 'file_list' '{}').structuredContent.folders)
if ($folders.Count -eq 0) { Write-Host 'The server reports no folder it may use.'; exit 1 }
$work = Join-Path $folders[0] 'live-check'
New-Item -ItemType Directory -Force -Path $work | Out-Null

$modelPath = ''
if ($Model) {
    if (-not (Test-Path $Model)) { Write-Host 'The path given with -Model does not exist.'; exit 1 }
    $source = Get-Item $Model
    if ($source.PSIsContainer) {
        $suffixes = @('.stl', '.step', '.stp', '.obj', '.3mf')
        $source = Get-ChildItem $source.FullName -File | Where-Object { $suffixes -contains $_.Extension.ToLower() -and $_.Name -notlike '*.gcode.3mf' } | Select-Object -First 1
        if (-not $source) { Write-Host 'No model file in the folder given with -Model.'; exit 1 }
    }
    Copy-Item $source.FullName -Destination $work -Force
    $modelPath = Join-Path $work $source.Name
}

$stamp = Get-Date -Format 'yyyyMMdd-HHmmss'
$number = 0
foreach ($line in Get-Content $Steps -Encoding UTF8) {
    $line = $line.Trim()
    if (-not $line -or $line.StartsWith('#')) { continue }
    $fields = $line -split '\t|\s\|\s', 3
    if ($fields.Count -lt 2) { Write-Host ("SKIP  not a step: {0}" -f $line); continue }
    $label = $fields[0].Trim()
    $tool = $fields[1].Trim()
    $arguments = '{}'
    if ($fields.Count -eq 3 -and $fields[2].Trim()) { $arguments = $fields[2].Trim() }
    $arguments = $arguments.Replace('$WORK', (Json-Text $work)).Replace('$MODEL', (Json-Text $modelPath))
    $number++
    try {
        $result = Invoke-Raw $tool $arguments
    } catch {
        Write-Host ("FAIL  {0} ({1}): {2}" -f $label, $tool, $_.Exception.Message)
        $script:failed++
        continue
    }
    Write-Host ("OK    {0} ({1})" -f $label, $tool)
    foreach ($block in @($result.content)) {
        if ($block.type -eq 'image') {
            $file = Join-Path $work ("{0}-{1:D2}-{2}.png" -f $stamp, $number, ($label -replace '[^A-Za-z0-9_-]', '_'))
            [System.IO.File]::WriteAllBytes($file, [System.Convert]::FromBase64String($block.data))
            Write-Host ("      picture saved: {0}" -f (Split-Path $file -Leaf))
        } elseif ($Show -or $tool -like 'paint_*') {
            Write-Host ("      {0}" -f $block.text)
        }
    }
    if ($tool -in @('model_import', 'plate_arrange', 'plate_orient', 'project_open')) { Wait-Idle }
}

Write-Host ''
Write-Host ("Pictures written to the folder: {0}" -f (Split-Path $work -Leaf))
if ($script:failed -gt 0) { Write-Host ("{0} step(s) failed." -f $script:failed); exit 1 }
Write-Host 'All steps answered.'
