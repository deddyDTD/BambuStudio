# Roadmap

Each stage ends with something a user can try. A stage is done when its tools have tests and
its section of the specification matches the code.

| Stage | Delivers | Tools |
|---|---|---|
| 0 | Fork builds unchanged on the upstream workflows; **the unmodified build is tested against a real printer** (plugin loads, printers are listed, a job can be sent); server skeleton, token, Preferences switch | `app_status` |
| 1 | The assistant can see: project, plates, objects, settings, a rendered view | 3.1, read half of 3.2 |
| 2 | The assistant can change settings and presets | write half of 3.2 |
| 3 | The assistant can build a plate: import, transform, arrange, orient | 3.3 |
| 4 | Slice, read the result, export | 3.5 |
| 5 | Filament remap and per-object colour; then painting by rule | 3.4 |
| 6 | Printer state and loaded filaments, read only | read half of 3.6 |
| 7 | Send to printer, with confirmation | rest of 3.6 |
| 8 | Pick a model from the online library and bring it into a project, if open question 6 allows it | to be designed |

## Progress

- Stage 0, build: the fork builds on Windows x64 with two small build fixes (Boost.Locale with
  CMake 4, Node.js extraction on Windows). The upstream `Build all` workflow starts nine
  variants per run, which was enough for GitHub to pause Actions on the fork; the fork-only
  workflow `mcp_build_windows.yml` builds Windows x64 alone.
- Stage 0, printer test: **not done yet.** The owner of the fork chose to start the server
  skeleton first. Nothing up to stage 5 depends on the outcome; stages 6 and 7 do.
- Stage 0, skeleton: server, token, `app_status` and the Preferences switch are written.
  Tried against the running window on Windows x64: the switch starts the server and
  `app_status` answers. A folder named `configuration` next to the executable keeps the
  settings of the fork apart from an installed upstream Bambu Studio.
- Stages 1 to 4 and the first half of 5: thirty-five tools are written, listed in section 2.1
  of the specification. They cover looking at the project, reading and changing settings,
  choosing presets, opening, saving and importing, moving and copying objects, plates,
  arrange and orient, filament colours and per-object filaments, slicing, slice results and
  export. Built on Windows x64 and tried against the running window with
  `mcp/tests/live_check.ps1` and `mcp/tests/live_edit_check.ps1`: every call answered, and the
  sliced file showed the copy, the colours and the changed settings. `project_new`,
  `project_open` and `preset_select` were not called in that trial.
- Colour painting and `filament_remove`: built on Windows x64 and tried against the running
  window with `mcp/tests/live_paint_check.ps1` and by an assistant connected to the server,
  which coloured a figure with four filaments. Painting lands where the picture says. That
  trial asked for closer pictures, a fill that stops at edges, a brush stroke, a depth limit
  and a way to ask what a point of a picture shows.
- Answer to that trial: `view_render` is now drawn by the server with a free direction, focus
  on one object and zoom, and returns a frame object the other tools accept; `paint_view_fill`
  stops at edges, at a radius and at a change of colour; `paint_view_stroke`, `view_pick` and
  `paint_replace` are new; painting on a picture takes `depth_mm` and can return the picture
  after the change. Built on Windows x64 and tried by an assistant connected to the server on
  a figure of 1.2 million triangles: pictures and frames were exact, a painted project was
  saved, reopened and read back identical. Left over: stains where `depth_mm` reached a
  body lying behind, a fill that either flooded or left holes on a smooth model, dark colours
  drawn flat.
- Answer to the second trial: `depth_mm` stays on joined surface (`connected`), `only_over`
  paints only over given colours, `dry_run` shows a painting without doing it,
  `paint_view_fill` takes an outline (`within`) and several points, `view_render` has
  `shading` `shape` and `edges` and lights dark colours, `view_pick` takes several points and
  reports depth, `paint_info` counts zones, `paint_despeckle` removes small ones, and the
  frame object carries its plate. Built on Windows x64 and tried by the connected assistant:
  all of it worked except that `connected` changed nothing on a figure made of one mesh,
  the fill with an outline also painted hidden faces, and `paint_shape` with `dry_run`
  returned no picture.
- Answer to the third trial: `depth_mm` now wraps around what is shown instead of following
  the mesh; `paint_view_fill` stays on the shown surface and takes `max_turn_deg`;
  `paint_shape`, `paint_despeckle` and the new `paint_smooth` return pictures; `paint_shape`
  has a `cylinder`; `slice_result` reports the warnings of the slicing steps;
  `support_check`, `overhangs` in `view_render` and the `support` argument of the painting
  tools are new. Built on Windows x64 and tried by the connected assistant: the wrapping
  depth removed the stain behind the fist, the fill stayed on the shown surface, supports
  could be forced and blocked, and stroke, applied fill, `through`, `filament_add`,
  `filament_remove` and `export_gcode` worked. Left over: a cylinder with round ends, crumbs
  after `paint_smooth`, overhangs drawn in the colour of the model, no way to see generated
  supports, an empty `process_warnings`.
- Answer to the fourth trial: the cylinder ends flat, `paint_smooth` removes its crumbs,
  overhangs are drawn in magenta on paled colours, `view_render` draws generated supports
  (`sliced_supports`) and `slice_result` lists support layers per object. Syntax checked
  against the application headers; **not yet built and not yet tried against the running
  window.**
- Known gap: `process_warnings` stayed empty for a figure with overhangs and supports off.
  Not known whether the window shows a notice in that case.
- Known gap: `max_turn_deg` did not isolate a cuff from the hand on a smooth figure.
- Known gap: `plate_arrange` moved a single small object off the plate right after
  `model_import`, without arguments and with `all`; after an undo, with `plate` 1, it left
  it in place. The position matches the place the arrange job gives to an item it reports
  as not fitting. Cause not found.
- Known gap: undo right after `filament_remove` brings back painting that refers to the
  removed slot.
- Known gap: importing a 3MF that does not come from Bambu Studio opens the colour
  simplification dialog of the window, and the tool waits for it.
- Still to do in stages 1 to 5: `preset_save`, `filament_remap`, and a Preferences entry for
  the allowed folders.

## Open questions

1. **Network plugin in a self-built binary.** Upstream compares the publisher of the
   application with the publisher of the plugin when the application is signed, and loads the
   plugin without that comparison when it is not (`NetworkAgent::initialize_network_module`).
   Whether the plugin itself accepts every operation from a third-party build is not visible in
   the source and must be tested on a real printer. Direct printing is the point of the project, so this test is part of stage 0, before any MCP code is written.
2. **Printer-side authorisation.** What a third-party build may send depends on printer
   firmware and on the mode the printer is in (cloud, LAN, developer mode). To be checked
   against Bambu Lab's current documentation before stage 6 is designed in detail.
3. **Gradient colouring.** Whether a blend between two filaments can be produced by rule, and
   what it means physically on a printer that switches filaments, needs a study of the
   painting code and a test print.
4. **Port and discovery.** Fixed default port or a port file in the configuration folder.
5. **Build time.** Measured on Windows x64: about one hour for the dependencies (cached
   afterwards) and about one hour and a quarter for the application.
6. **Online model library.** Choosing a model from the library inside the application is a
   wanted feature. The library is an online service of Bambu Lab shown in an embedded web
   view; what can be driven from a tool, and what its terms of use allow, has not been studied.
