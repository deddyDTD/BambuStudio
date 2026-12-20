# Calls the tools of the MCP server of a running Bambu Studio that change
# nothing in the project, and prints one line per tool. The token is read from the configuration file of
# the running application and is never printed.
#
# Usage: start the application, switch the MCP server on in Preferences, then
#   powershell -ExecutionPolicy Bypass -File live_check.ps1
# Add -Show to print the full answers as well.
param([switch]$Show)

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

function Invoke-Tool([string]$name, $arguments) {
    $script:id++
    $body = @{ jsonrpc = '2.0'; id = $script:id; method = 'tools/call'; params = @{ name = $name; arguments = $arguments } } | ConvertTo-Json -Depth 10 -Compress
    try {
        $answer = Invoke-RestMethod -Method Post -Uri $uri -Headers $headers -ContentType 'application/json' -Body $body
    } catch {
        Write-Host ("FAIL  {0}: {1}" -f $name, $_.Exception.Message)
        $script:failed++
        return $null
    }
    if ($answer.error) {
        Write-Host ("FAIL  {0}: {1}" -f $name, $answer.error.message)
        $script:failed++
        return $null
    }
    if ($answer.result.isError) {
        Write-Host ("FAIL  {0}: {1}" -f $name, $answer.result.content[0].text)
        $script:failed++
        return $null
    }
    Write-Host ("OK    {0}" -f $name)
    if ($Show) { Write-Host $answer.result.content[0].text }
    return $answer.result.structuredContent
}

$empty = @{}
$status = Invoke-Tool 'app_status' $empty
$project = Invoke-Tool 'project_info' $empty
$null = Invoke-Tool 'plate_list' $empty
if ($project -and $project.objects.Count -gt 0) {
    $null = Invoke-Tool 'object_info' @{ object = 1 }
    $null = Invoke-Tool 'config_get' @{ scope = 'object'; object = 1 }
} else {
    Write-Host 'SKIP  object_info: the project has no object'
}
$null = Invoke-Tool 'option_search' @{ query = 'infill density' }
$null = Invoke-Tool 'option_describe' @{ key = 'layer_height' }
$null = Invoke-Tool 'preset_list' @{ type = 'printer' }
$null = Invoke-Tool 'preset_list' @{ type = 'process' }
$null = Invoke-Tool 'preset_list' @{ type = 'filament' }
$null = Invoke-Tool 'config_get' @{ scope = 'process'; keys = @('layer_height', 'wall_loops', 'sparse_infill_density') }
$null = Invoke-Tool 'config_get' @{ scope = 'printer'; keys = @('printable_area', 'printable_height', 'nozzle_diameter') }
$null = Invoke-Tool 'config_get' @{ scope = 'filament'; filament = 1; keys = @('filament_type', 'nozzle_temperature') }
$null = Invoke-Tool 'config_get' @{ scope = 'project' }
$null = Invoke-Tool 'config_get' @{ scope = 'plate'; plate = 1 }
$null = Invoke-Tool 'file_list' $empty
$null = Invoke-Tool 'slice_status' $empty
$null = Invoke-Tool 'view_render' @{ plate = 1; size = 256 }

if ($script:failed -gt 0) { Write-Host ("{0} tool call(s) failed." -f $script:failed); exit 1 }
Write-Host 'All tool calls answered.'
