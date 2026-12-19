# BambuStudio MCP

An independent fork of [Bambu Studio](https://github.com/bambulab/BambuStudio) that adds a
built-in [Model Context Protocol](https://modelcontextprotocol.io) server, so that an AI
assistant can drive the slicer the way a person does: open projects, place and edit models,
read and change every setting, slice, export, and hand a job to a printer.

**Status: stage 0 in progress.** The server skeleton exists (`src/slic3r/GUI/Mcp/`) with one
tool, `app_status`. It is off by default and has no Preferences entry yet: see
[SPEC.md](SPEC.md), section 2.1, for how to turn it on. Nothing else is implemented.

## What this is not

- It is **not an official Bambu Lab product** and is not affiliated with, endorsed by or
  supported by Bambu Lab. "Bambu Studio" and "Bambu Lab" are names of their respective owner.
- It does not replace, patch or reverse engineer the closed-source network plugin. Anything
  that reaches a printer goes through the same plugin interface the stock application uses.

## Goal

A person keeps a queue of models. The assistant, connected over MCP, can:

1. open each model or project and look at it (objects, plates, settings, a rendered view);
2. prepare it following the user's own rules (orientation, arrangement, supports, profiles);
3. change what the user asks for, for example swap one filament colour for another;
4. slice, report time, material use and warnings;
5. send the job to a printer once the loaded filaments match, with the user's confirmation.

The long-term target is that every setting and every action available in the window is also
available as an MCP tool. The road there is staged: see [ROADMAP.md](ROADMAP.md).

## Documents

| File | Content |
|---|---|
| [SPEC.md](SPEC.md) | Architecture, transport, tool catalogue, safety model |
| [ROADMAP.md](ROADMAP.md) | Stages, what each one delivers, open questions |
| [CONTRIBUTING.md](CONTRIBUTING.md) | Project rules: branches, upstream sync, code and review rules |
| [SECURITY.md](../SECURITY.md) | Threat model and how to report a problem |

## Licence

Same as upstream: GNU Affero General Public License v3.0 (see `LICENSE` in the repository
root). All changes made by this fork are published in this repository under that licence.
Upstream copyright notices are kept as they are.
