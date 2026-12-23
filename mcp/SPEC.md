# Specification

Version 0.1 (draft). Based on a reading of upstream `master` at commit `e80c5de` (December 2026, after release v02.09.02.65).

## 1. Principles

1. **One code path.** A tool calls the same function the window calls. No second slicing or
   project logic lives in the MCP layer.
2. **Off by default.** The server starts only when the user turns it on in Preferences.
3. **Local only.** It listens on the loopback interface and requires a token.
4. **Read before write.** Every stage ships its read tools first.
5. **Physical actions need a person.** Starting, pausing or stopping a print asks for a
   confirmation in the window unless the user has explicitly switched that off.
6. **Small footprint on upstream.** New code lives in its own folder and touches upstream
   files in as few lines as possible, so that syncing stays cheap.

## 2. Architecture

```
AI client  <--MCP (Streamable HTTP, 127.0.0.1)-->  McpServer  -->  UI thread  -->  Plater / presets / device
```

- **Location.** New folder `src/slic3r/GUI/Mcp/`. Upstream files change only to start and
  stop the server and to add the Preferences entry.
- **Transport.** MCP Streamable HTTP on `127.0.0.1`. The application already embeds a
  Boost.Asio HTTP listener (`src/slic3r/GUI/HttpServer.hpp`, loopback, used for the login
  callback); the MCP server follows the same pattern on its own port and does not reuse that
  listener. Default port to be chosen; it is configurable.
- **Threading.** Requests arrive on the server thread. Every call that touches the project,
  the scene or the presets is posted to the wxWidgets UI thread and the request waits for
  the result. Long operations (slicing, sending) return a job id and are polled.
- **Authentication.** A random token is generated when the server is first enabled, stored in
  the application's own configuration and shown in Preferences for the user to copy into the
  client. Requests without it are refused. The `Origin` header is checked.
- **Protocol subset.** `initialize`, `ping`, `tools/list` and `tools/call`, answered as plain
  JSON (no event stream, no sessions, no batches). Protocol revisions `2025-03-26`,
  `2025-06-18` and `2025-11-25` are accepted.
- **Headless use.** The existing command line already slices and exports without a window
  (`--slice`, `--arrange`, `--orient`, `--load_settings`, `--load_filaments`, `--export_3mf`,
  `--export_slicedata`, `--info` and others). A later stage may expose the same tools from a
  windowless process; the first target is the running window.

### 2.1 Current state of the implementation

Forty-seven tools are implemented. None of them talks to a printer.

| Group | Tools |
|---|---|
| Look | `app_status`, `project_info`, `plate_list`, `object_info`, `view_render`, `view_pick`, `file_list` |
| Settings, read | `option_search`, `option_describe`, `preset_list`, `config_get` |
| Settings, change | `config_set`, `preset_select`, `filament_set_colour`, `filament_add`, `filament_remove`, `object_set_filament` |
| Colour painting | `paint_info`, `paint_shape`, `paint_view_polygon`, `paint_view_stroke`, `paint_view_fill`, `paint_replace`, `paint_despeckle`, `paint_smooth`, `paint_clear` |
| Supports | `support_check`; painting supports is the `support` argument of `paint_shape`, `paint_view_polygon` and `paint_view_stroke` |
| Project | `project_new`, `project_open`, `project_save`, `model_import` |
| Objects | `object_transform`, `object_copy`, `object_delete` |
| Plates | `plate_add`, `plate_remove`, `plate_select`, `plate_set`, `plate_arrange`, `plate_orient` |
| History | `undo`, `redo` |
| Slicing | `slice_start`, `slice_status`, `slice_result`, `export_gcode`, `export_sliced_3mf` |

Differences from the catalogue in section 3, which stays the plan:

- `plate_info` is part of `plate_list`. `export_3mf` is split into `project_save` (project) and
  `export_sliced_3mf` (sliced file). `object_copies` became `object_copy`: like the Clone
  command of the window, a copy is a new object. `object_move_to_plate` is done with
  `object_transform` and its `plate` argument. `filament_list` is part of `project_info`.
- `config_get` covers the scopes printer, process, filament, project, plate, object and part;
  layer-range overrides are reported by `object_info`. `config_set` covers printer, process,
  filament (only the preset open in the filament settings), object and part. Values are strings
  in the format of the configuration files.
- Painting is done with `paint_shape` (the whole surface, a height range, a box or a sphere,
  optionally only faces turned one way) and with `paint_view_polygon`, `paint_view_stroke` and
  `paint_view_fill`, which take positions on a picture from `view_render`. They replace the
  planned `paint_fill`.
- Not written yet: `preset_save`, `filament_remap`, `paint_gradient`, `plate`-level
  `config_set`, and everything in 3.6.

Rules the tools follow:

- **Files.** A tool reads or writes a file only inside the folder `BambuStudio MCP` in the
  user's documents (created on first use) or a folder listed under `mcp_allowed_folders` in
  the `app` section of the configuration file, separated by `;`. Paths are resolved before the
  check, so links cannot lead outside. Existing files are replaced only with `overwrite`.
- **Secrets and code.** Options that can hold print host credentials (`print_host*`,
  `printhost_*`) are never returned and never set. Options holding G-code or post-processing
  scripts can be read and cannot be set.
- **Unsaved work.** `project_new` and `project_open` refuse to drop unsaved changes, and
  `preset_select` refuses to drop unsaved setting changes, unless the caller says so.
- **Questions in the window.** Tools call the functions the window calls. Where upstream asks
  the user a question (units of a very small model, a project made for another printer, a
  setting that conflicts with another), the question appears in the window and the tool call
  waits for the answer.
- **Background work.** `slice_start`, `plate_arrange` and `plate_orient` return at once; the
  caller waits with `slice_status` or `app_status`. Tools that change the project are refused
  while such work is running.
- **Pictures.** `view_render` returns a PNG as an MCP image content block. The server draws
  the picture itself (`McpView.cpp`), without the graphics card and without perspective, from
  any direction, framed on the plate or on one object, with a zoom rectangle. `shading`
  `shape` draws the relief alone in grey; `edges` draws the edges sharper than `angle_deg`.
  The answer holds a `frame` object (plate, direction, centre, extent in mm). The tools that
  take positions on a picture accept that object alone, so they work on exactly the picture
  that was looked at. Positions are fractions of the picture from its top left corner.
- **Painting.** The painting tools change the data the Color Painting tool of the window
  edits. Triangles crossed by the edge of the painted area are subdivided down to
  `detail_mm`; `paint_view_fill` and `paint_despeckle` work on whole triangles. Painting on a
  picture reaches the surface the picture shows, or `depth_mm` behind it, or everything with
  `through`. `depth_mm` wraps around what is shown: it follows the surface for at most that
  far and does not step onto hidden surface that faces the camera from more than 1.5 mm
  behind, which is another layer of the model even where both are one mesh; `connected`
  false turns that off. `paint_view_fill` stays on the shown surface in the same way. `only_over` limits a painting to
  surface that has one of the listed slots now (0: not painted); inside triangles that hold
  several colours it works piece by piece. `dry_run` changes nothing and answers with the
  area and a picture of what would be painted. `paint_view_fill` takes several starting
  points and an outline, `within`, it never leaves. `paint_info` with `islands` counts the
  separate patches of every slot and lists the smallest; `paint_smooth` evens out borders
  on fine meshes. `paint_shape` has a `cylinder`, the band around a limb.
- **Supports.** `support_check` measures the overhanging surface of an object before
  slicing, and `view_render` shows it with `overhangs`. The painting tools paint supports
  when given `support` (`enforce`, `block`, `none`) in place of `filament`; `view_render`
  with `shading` `supports` shows them. `slice_result` reports as `process_warnings` what
  the slicing steps said, and per object the number of support layers and their height
  range; `view_render` with `sliced_supports` draws the supports a slice generated. The tools are refused while a tool
  of the 3D view is open in the window.

It is switched on and off in Preferences
("Enable the MCP server for AI assistants"), which takes effect at once and offers to copy
the connection settings for a client. The settings live in the `app` section of the
application configuration file (`BambuStudio.conf` in the application data folder):

| Key | Value |
|---|---|
| `mcp_server_enabled` | `true` to run the server. Default: absent, server off |
| `mcp_server_port` | port as a string, 1024 to 65535. Default `17381`. No Preferences entry: edit the file with the application closed |
| `mcp_server_token` | written by the application on the first start with the server enabled |

The endpoint is `http://127.0.0.1:<port>/mcp`. Every request needs the header
`Authorization: Bearer <token>`. The token is a secret: anyone who can read it can drive the
application, so remove it before sharing the configuration file.

Requests are refused when the `Host` header is not the loopback host, when an `Origin` header
names another site, when the token is missing or wrong, and when the body is larger than
4 MiB. The token is never read from the URL.

Tools run one at a time: a call waits for the previous one to finish.

## 3. Tool catalogue

Names are provisional. "R" reads, "W" changes the project, "P" acts on a printer.

### 3.1 Application and project (R)

| Tool | Returns |
|---|---|
| `app_status` | version, open project, selected printer/process/filament presets, busy state |
| `project_info` | plates, objects, parts, instances, filaments in use, unsaved changes |
| `plate_list` / `plate_info` | per plate: objects, bed type, print sequence, slice state |
| `object_info` | size, volume, transform, per-object overrides, painted data present or not |
| `view_render` | PNG of a plate or object from a chosen camera, for the model to look at |

### 3.2 Settings (R, then W)

Upstream defines about 620 configuration options in `src/libslic3r/PrintConfig.cpp`, each with
type, label, tooltip, limits and enumeration values. The MCP layer generates its option
catalogue from those definitions instead of listing options by hand, which is what makes
"every parameter" reachable and keeps it in step with upstream.

| Tool | Purpose |
|---|---|
| `option_search` / `option_describe` | find an option by word; type, unit, range, allowed values |
| `config_get` | effective value at a scope: printer, process, filament, plate, object, part, layer range |
| `config_set` | change values at a scope; returns what changed and any validation message |
| `preset_list` / `preset_select` | printer, process and filament presets; user presets included |
| `preset_save` | save the current modified settings as a user preset |

### 3.3 Scene editing (W)

| Tool | Purpose |
|---|---|
| `project_open` / `project_new` / `project_save` | 3MF projects |
| `model_import` | add STL, STEP, 3MF, OBJ files to a plate |
| `object_transform` | move, rotate, scale, mirror |
| `object_copies` / `object_delete` / `object_move_to_plate` | instances and plates |
| `plate_add` / `plate_remove` / `plate_arrange` / `plate_orient` | plate handling, auto arrange, auto orient |
| `undo` / `redo` | the window's own history |

### 3.4 Filaments and colour (W)

| Tool | Purpose |
|---|---|
| `filament_list` / `filament_set` | project filament slots: preset, colour, type |
| `filament_remap` | replace one slot with another across the project ("red becomes yellow") |
| `object_set_filament` | assign a slot to an object or a part |
| `paint_fill` | colour by rule: whole object, by height range, by connected region |
| `paint_gradient` | blend between two slots along an axis |

`paint_gradient` is the least certain item. The colour painting tool in upstream carries
gradient-related data (`GLGizmoMmuSegmentation`), but how far it can be driven without the
mouse has not been studied yet. See the roadmap.

### 3.5 Slicing and export (W)

| Tool | Purpose |
|---|---|
| `slice_start` / `slice_status` | one plate or all; progress |
| `slice_result` | time, filament use per slot, layer count, warnings and errors as shown in the window |
| `export_gcode` / `export_3mf` | to a path the user has allowed |

### 3.6 Printers (R, then P)

| Tool | Purpose |
|---|---|
| `printer_list` / `printer_status` | bound printers, state, temperatures, current job |
| `printer_filaments` | what is loaded: slots, material, colour, remaining amount when reported |
| `print_check` | compare the sliced plate with the loaded filaments and report mismatches |
| `print_send` | send a sliced plate with a slot mapping; asks for confirmation in the window |
| `print_pause` / `print_resume` / `print_stop` | asks for confirmation in the window |

These tools call the application's existing device layer, which in turn calls the
closed-source network plugin. The fork adds no protocol of its own.

### 3.7 Batch helper

`queue_run` is not a tool of the server. A queue of twenty models is the client's job: it
calls the tools above in a loop and applies the user's rules. The server stays simple.

## 4. Safety model

- Confirmation classes: **none** for R, **optional** for W (off by default, the window's undo
  covers it), **required** for P (can be relaxed per printer by the user).
- File access is limited to folders the user lists in Preferences.
- Custom G-code fields can be read; writing them is a separate permission, off by default.
- Every call is written to a local log with time, tool and outcome. Tokens and printer access
  codes are never logged and never returned by any tool.
- The server refuses to start if it cannot bind to loopback only.

## 5. Out of scope

- Cloud accounts and the store.
- The online model library, for now: see the roadmap, open question 6.
- Any change to how the network plugin is loaded or verified.
- A hosted or remote MCP endpoint.
