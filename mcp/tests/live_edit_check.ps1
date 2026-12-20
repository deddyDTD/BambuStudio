# Calls the tools of the MCP server of a running Bambu Studio that change the
# project: import, move, copy, arrange, filaments, settings, plates, undo,
# slicing and export. Prints one line per step. The token is read from the
# configuration file of the running application and is never printed.
#
# Start the application with an EMPTY project and the MCP server switched on.
#
# Usage:
#   powershell -ExecutionPolicy Bypass -File live_edit_check.ps1 -Model <file or folder>
#
# -Model is a model file (.stl, .step, .stp, .obj, .3mf) or a folder holding
# one. It is copied into the "live-check" folder inside the first folder the
# server may use; everything the check writes goes there too. Without -Model
# the first model file that file_list reports is used.
param([string]$Model = '', [switch]$Show)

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

# Returns the structured answer of a tool, or $null when the call failed.
function Invoke-Tool([string]$label, [string]$name, $arguments, [switch]$Quiet) {
    $script:id++
    $body = @{ jsonrpc = '2.0'; id = $script:id; method = 'tools/call'; params = @{ name = $name; arguments = $arguments } } | ConvertTo-Json -Depth 10 -Compress
    $bytes = [System.Text.Encoding]::UTF8.GetBytes($body)
    $message = $null
    $answer = $null
    try {
        $answer = Invoke-RestMethod -Method Post -Uri $uri -Headers $headers -ContentType 'application/json; charset=utf-8' -Body $bytes -TimeoutSec 300
    } catch {
        $message = $_.Exception.Message
    }
    if (-not $message -and $answer.error) { $message = $answer.error.message }
    if (-not $message -and $answer.result.isError) { $message = $answer.result.content[0].text }
    if ($message) {
        Write-Host ("FAIL  {0}: {1}" -f $label, $message)
        $script:failed++
        return $null
    }
    if (-not $Quiet) { Write-Host ("OK    {0}" -f $label) }
    if ($Show -and -not $Quiet) {
        foreach ($block in $answer.result.content) { if ($block.type -eq 'text') { Write-Host $block.text } }
    }
    if ($name -eq 'view_render') { return $answer.result }
    return $answer.result.structuredContent
}

function Wait-Idle([int]$seconds) {
    $deadline = (Get-Date).AddSeconds($seconds)
    while ((Get-Date) -lt $deadline) {
        Start-Sleep -Milliseconds 500
        $status = Invoke-Tool 'app_status' 'app_status' @{} -Quiet
        if (-not $status) { return $false }
        $busy = $status.busy
        if (-not ($busy.slicing -or $busy.job -or $busy.arranging -or $busy.loading)) { return $true }
    }
    Write-Host ("FAIL  the application was still busy after {0} seconds" -f $seconds)
    $script:failed++
    return $false
}

function Note([string]$text) { Write-Host ("      {0}" -f $text) }

$empty = @{}
$modelSuffixes = @('.stl', '.step', '.stp', '.obj', '.3mf')

$project = Invoke-Tool 'project_info' 'project_info' $empty
if (-not $project) { exit 1 }
if (@($project.objects).Count -gt 0) {
    Write-Host 'The project is not empty. Start a new project in the window, then run this check again.'
    exit 1
}

$files = Invoke-Tool 'file_list' 'file_list' $empty
if (-not $files -or @($files.folders).Count -eq 0) { Write-Host 'The server reports no folder it may use.'; exit 1 }
$work = Join-Path @($files.folders)[0] 'live-check'
New-Item -ItemType Directory -Force -Path $work | Out-Null

$modelPath = ''
if ($Model) {
    if (-not (Test-Path $Model)) { Write-Host 'The path given with -Model does not exist.'; exit 1 }
    $source = Get-Item $Model
    if ($source.PSIsContainer) {
        $source = Get-ChildItem $source.FullName -File | Where-Object { $modelSuffixes -contains $_.Extension.ToLower() -and $_.Name -notlike '*.gcode.3mf' } | Select-Object -First 1
        if (-not $source) { Write-Host 'No model file in the folder given with -Model.'; exit 1 }
    }
    Copy-Item $source.FullName -Destination $work -Force
    $modelPath = Join-Path $work $source.Name
} else {
    $found = @($files.files) | Where-Object { $_.kind -eq 'model' -or $_.kind -eq 'project or model' } | Select-Object -First 1
    if (-not $found) { Write-Host 'No model file in the folders the server may use. Give one with -Model.'; exit 1 }
    $modelPath = $found.path
}
Note ("model: {0}" -f (Split-Path $modelPath -Leaf))

$stamp = Get-Date -Format 'yyyyMMdd-HHmmss'

# Import
$imported = Invoke-Tool 'model_import' 'model_import' @{ paths = @($modelPath) }
$null = Wait-Idle 120
$object = 0
if ($imported -and @($imported.objects).Count -gt 0) { $object = [int]@($imported.objects)[0].object }
if ($object -lt 1) {
    Write-Host 'Nothing was imported: the remaining steps need an object.'
    Write-Host ("{0} step(s) failed." -f $script:failed)
    exit 1
}
$info = Invoke-Tool 'object_info' 'object_info' @{ object = $object }

# Move, rotate, scale
$moved = Invoke-Tool 'object_transform move_by' 'object_transform' @{ object = $object; move_by = @(20, 10, 0) }
if ($moved) { Note ("position: {0}" -f (@($moved.position) -join ', ')) }
$null = Invoke-Tool 'object_transform rotation' 'object_transform' @{ object = $object; rotation_deg = @(0, 0, 45) }
$null = Invoke-Tool 'object_transform scale' 'object_transform' @{ object = $object; scale = 1.1 }
$null = Invoke-Tool 'undo' 'undo' $empty
$null = Invoke-Tool 'redo' 'redo' $empty

# Copy and arrange
$copied = Invoke-Tool 'object_copy' 'object_copy' @{ object = $object; copies = 1 }
$copy = 0
if ($copied -and @($copied.objects).Count -gt 0) { $copy = [int]@($copied.objects)[0].object }
$null = Invoke-Tool 'plate_arrange' 'plate_arrange' $empty
$null = Wait-Idle 120

# Filaments and colours
$null = Invoke-Tool 'filament_set_colour' 'filament_set_colour' @{ filament = 1; colour = '#00A0FF' }
$added = Invoke-Tool 'filament_add' 'filament_add' @{ colour = '#FF3020' }
if ($added -and $copy -ge 1) {
    $null = Invoke-Tool 'object_set_filament' 'object_set_filament' @{ object = $copy; filament = [int]$added.filament }
} else {
    Write-Host 'SKIP  object_set_filament: no copy or no new filament slot'
}

# Settings
$null = Invoke-Tool 'config_set process' 'config_set' @{ scope = 'process'; values = @{ sparse_infill_density = '20%'; wall_loops = '3' } }
$check = Invoke-Tool 'config_get process' 'config_get' @{ scope = 'process'; keys = @('sparse_infill_density', 'wall_loops') }
$null = Invoke-Tool 'config_set object' 'config_set' @{ scope = 'object'; object = $object; values = @{ wall_loops = '4' } }
$null = Invoke-Tool 'config_get object' 'config_get' @{ scope = 'object'; object = $object }

# Plates
$null = Invoke-Tool 'plate_add' 'plate_add' $empty
$null = Invoke-Tool 'plate_set' 'plate_set' @{ plate = 2; name = 'live check' }
$null = Invoke-Tool 'plate_remove' 'plate_remove' @{ plate = 2 }
$null = Invoke-Tool 'plate_select' 'plate_select' @{ plate = 1 }
$null = Invoke-Tool 'plate_orient' 'plate_orient' @{ plate = 1 }
$null = Wait-Idle 120
$null = Invoke-Tool 'plate_arrange (after orient)' 'plate_arrange' @{ plate = 1 }
$null = Wait-Idle 120

# Picture
$picture = Invoke-Tool 'view_render' 'view_render' @{ plate = 1; size = 512 }
if ($picture) {
    $image = @($picture.content) | Where-Object { $_.type -eq 'image' } | Select-Object -First 1
    if ($image) {
        $pictureFile = Join-Path $work ("plate-$stamp.png")
        [System.IO.File]::WriteAllBytes($pictureFile, [System.Convert]::FromBase64String($image.data))
        Note ("picture saved: {0}" -f (Split-Path $pictureFile -Leaf))
    } else {
        Write-Host 'FAIL  view_render: the answer holds no image'
        $script:failed++
    }
}

# Save the project before slicing
$null = Invoke-Tool 'project_save' 'project_save' @{ path = (Join-Path $work "project-$stamp.3mf") }

# Slice
$sliced = $false
$started = Invoke-Tool 'slice_start' 'slice_start' @{ plate = 1 }
if ($started) {
    $deadline = (Get-Date).AddSeconds(900)
    while ((Get-Date) -lt $deadline) {
        Start-Sleep -Seconds 2
        $state = Invoke-Tool 'slice_status' 'slice_status' $empty -Quiet
        if (-not $state) { break }
        $plate = @($state.plates)[0]
        if (-not $state.slicing) { $sliced = [bool]$plate.sliced; break }
    }
    if ($sliced) {
        Write-Host 'OK    slicing finished'
    } else {
        Write-Host 'FAIL  slicing did not finish with a valid result: look at the notifications in the window'
        $script:failed++
    }
}

if ($sliced) {
    $result = Invoke-Tool 'slice_result' 'slice_result' @{ plate = 1 }
    if ($result) { Note ("print time: {0} s, layers: {1}" -f $result.print_time_seconds, $result.layer_count) }
    $null = Invoke-Tool 'export_gcode' 'export_gcode' @{ plate = 1; path = (Join-Path $work "plate-$stamp.gcode") }
    $null = Invoke-Tool 'export_sliced_3mf' 'export_sliced_3mf' @{ plate = 1; path = (Join-Path $work "plate-$stamp.gcode.3mf") }
} else {
    Write-Host 'SKIP  slice_result, export_gcode, export_sliced_3mf: nothing sliced'
}

# Remove the copy, then check the count
if ($copy -ge 1) { $null = Invoke-Tool 'object_delete' 'object_delete' @{ object = $copy } }
$final = Invoke-Tool 'project_info (end)' 'project_info' $empty
if ($final) { Note ("objects at the end: {0}" -f @($final.objects).Count) }

Write-Host ''
Write-Host 'Files written by this check:'
Get-ChildItem $work -File | Sort-Object Name | ForEach-Object { Write-Host ("      {0}  {1} bytes" -f $_.Name, $_.Length) }
Write-Host ''
if ($script:failed -gt 0) { Write-Host ("{0} step(s) failed." -f $script:failed); exit 1 }
Write-Host 'All steps answered.'
