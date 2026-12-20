# Calls the colour painting tools of the MCP server of a running Bambu Studio
# and saves a picture after every step, so the result can be judged by looking.
# The token is read from the configuration file of the running application and
# is never printed.
#
# Start the application with an EMPTY project and the MCP server switched on.
#
# Usage:
#   powershell -ExecutionPolicy Bypass -File live_paint_check.ps1 -Model <file or folder>
#
# -Model is a model file (.stl, .step, .stp, .obj, .3mf) or a folder holding
# one. It is copied into the "live-check" folder inside the first folder the
# server may use; the pictures are written there too.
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

# Import and arrange
$imported = Invoke-Tool 'model_import' 'model_import' @{ paths = @($modelPath) }
$null = Wait-Idle 120
$object = 0
if ($imported -and @($imported.objects).Count -gt 0) { $object = [int]@($imported.objects)[0].object }
if ($object -lt 1) { Write-Host 'Nothing was imported: the remaining steps need an object.'; exit 1 }
$null = Invoke-Tool 'plate_arrange' 'plate_arrange' $empty
$null = Wait-Idle 120

$project = Invoke-Tool 'project_info' 'project_info' $empty -Quiet
$height = 10.0
if ($project) {
    $entry = @($project.objects) | Where-Object { $_.object -eq $object } | Select-Object -First 1
    if ($entry -and $entry.size) { $height = [double]@($entry.size)[2] }
}
Note ("object height: {0} mm" -f $height)

function Save-Picture([string]$label, [string]$view) {
    $picture = Invoke-Tool ("view_render {0} {1}" -f $label, $view) 'view_render' @{ plate = 1; view = $view; size = 512 }
    if (-not $picture) { return }
    $image = @($picture.content) | Where-Object { $_.type -eq 'image' } | Select-Object -First 1
    if (-not $image) { Write-Host 'FAIL  view_render: the answer holds no image'; $script:failed++; return }
    $file = Join-Path $work ("paint-$stamp-$label-$view.png")
    [System.IO.File]::WriteAllBytes($file, [System.Convert]::FromBase64String($image.data))
    Note ("picture saved: {0}" -f (Split-Path $file -Leaf))
}

function Show-Answer($answer) {
    if ($answer) { Note ("changed: {0}, triangles touched: {1}" -f $answer.changed, $answer.triangles_touched) }
}

# Colours: slot 1 light grey, slot 2 red, slot 3 green, slot 4 blue
$null = Invoke-Tool 'filament_set_colour' 'filament_set_colour' @{ filament = 1; colour = '#D0D0D0' }
$red = Invoke-Tool 'filament_add red' 'filament_add' @{ colour = '#E02020' }
$green = Invoke-Tool 'filament_add green' 'filament_add' @{ colour = '#20A040' }
$blue = Invoke-Tool 'filament_add blue' 'filament_add' @{ colour = '#2040E0' }
if (-not ($red -and $green -and $blue)) { Write-Host 'The filament slots could not be added: the painting steps need them.'; exit 1 }
$redSlot = [int]$red.filament; $greenSlot = [int]$green.filament; $blueSlot = [int]$blue.filament

Save-Picture '0-start' 'iso'
Save-Picture '0-start' 'front'

# 1. Lower third in red, by height
Show-Answer (Invoke-Tool 'paint_shape height' 'paint_shape' @{ object = $object; filament = $redSlot; shape = 'height'; z_min = -1; z_max = ($height / 3.0) })
Save-Picture '1-height' 'iso'
Save-Picture '1-height' 'front'

# 2. A square in the middle of the front picture in green, visible surface only
$square = @(@(0.40, 0.40), @(0.60, 0.40), @(0.60, 0.60), @(0.40, 0.60))
Show-Answer (Invoke-Tool 'paint_view_polygon front' 'paint_view_polygon' @{ object = $object; filament = $greenSlot; plate = 1; view = 'front'; polygon = $square })
Save-Picture '2-polygon' 'front'
Save-Picture '2-polygon' 'rear'
Save-Picture '2-polygon' 'iso'

# 3. Faces turned upwards in blue
Show-Answer (Invoke-Tool 'paint_shape facing up' 'paint_shape' @{ object = $object; filament = $blueSlot; shape = 'all'; facing = @(0, 0, 1); facing_angle_deg = 30 })
Save-Picture '3-facing' 'iso'
Save-Picture '3-facing' 'top'

# 4. Fill from the centre of the iso picture in green
$fill = Invoke-Tool 'paint_view_fill' 'paint_view_fill' @{ object = $object; filament = $greenSlot; plate = 1; view = 'iso'; point = @(0.5, 0.5); angle_deg = 20; max_radius_mm = 15 }
if ($fill) { Note ("changed: {0}" -f $fill.changed) }
Save-Picture '4-fill' 'iso'

$info = Invoke-Tool 'paint_info' 'paint_info' @{ object = $object }
if ($info) {
    foreach ($part in @($info.parts)) {
        $areas = (@($part.painted) | ForEach-Object { "slot {0}: {1} mm2" -f $_.filament, $_.area_mm2 }) -join '; '
        Note ("part {0}: surface {1} mm2; {2}; unpainted {3} mm2" -f $part.part, $part.surface_mm2, $areas, $part.unpainted_mm2)
    }
}

# 5. Remove the blue slot, its paint goes to red
$null = Invoke-Tool 'filament_remove' 'filament_remove' @{ filament = $blueSlot; replace_with = $redSlot }
Save-Picture '5-removed' 'iso'

# 6. Undo, clear, undo
$null = Invoke-Tool 'undo' 'undo' $empty
$null = Invoke-Tool 'paint_clear' 'paint_clear' @{ object = $object }
Save-Picture '6-cleared' 'iso'
$null = Invoke-Tool 'undo (painting back)' 'undo' $empty
Save-Picture '7-restored' 'iso'

$null = Invoke-Tool 'project_save' 'project_save' @{ path = (Join-Path $work "paint-$stamp.3mf") }

Write-Host ''
Write-Host ("Pictures and project written to: {0}" -f (Split-Path $work -Leaf))
Get-ChildItem $work -File -Filter "paint-$stamp*" | Sort-Object Name | ForEach-Object { Write-Host ("      {0}  {1} bytes" -f $_.Name, $_.Length) }
Write-Host ''
if ($script:failed -gt 0) { Write-Host ("{0} step(s) failed." -f $script:failed); exit 1 }
Write-Host 'All steps answered.'
