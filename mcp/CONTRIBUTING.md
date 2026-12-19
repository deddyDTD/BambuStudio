# Project rules

## Branches

- `master` mirrors upstream and receives no commits of its own.
- `mcp` is the main branch of this fork. Work happens on topic branches merged into `mcp`.
- Upstream is merged into `mcp` at each upstream release tag. Conflicts are fixed in the merge
  commit, never by rewriting history.

## Code

- New code goes in `src/slic3r/GUI/Mcp/` and `mcp/`. A change to an upstream file needs a
  reason in the pull request and should be a few lines.
- A tool calls existing application functions on the UI thread. If the function a tool needs
  is tangled with a dialog, split the function upstream-style; do not copy its logic.
- Every tool has: a description written for a model, a JSON schema for its input, a test, and
  an entry in `SPEC.md`. The specification and the code change in the same pull request.
- Follow the surrounding upstream style. No reformatting of upstream files.
- No secrets, tokens, printer access codes, serial numbers or personal data in code, tests,
  logs, issues or screenshots.

## Tests

`McpProtocol` and `McpServer` do not depend on the application and are tested on their own.
With Boost headers installed, from the repository root:

```
g++ -std=c++17 -pthread -Isrc mcp/tests/core_test_server.cpp \
    src/slic3r/GUI/Mcp/McpProtocol.cpp src/slic3r/GUI/Mcp/McpServer.cpp -o core_test_server
python3 mcp/tests/test_core.py ./core_test_server
```

Code that touches the application (`McpService` and the tool files) can only be checked in a
full build and by calling the tools against the running window. On Windows, with the
application running and the server switched on, `mcp/tests/live_check.ps1` calls the tools
that change nothing in the project and prints one line per tool. It reads the port and the token from the
configuration file of the running application and never prints the token.

## Tool design

- One tool, one job. Read tools never change state.
- Results are structured and small. Large data (meshes, G-code) is returned as a path.
- Errors say what was wrong and what the caller can do next.
- Anything that moves a printer follows the confirmation rules in `SPEC.md` section 4.

## Licence and attribution

Contributions are accepted under AGPL-3.0, the licence of the project. Keep upstream
copyright notices. State in the pull request which upstream files were modified.

## Relationship with upstream

Bugs that also exist in upstream are reported upstream. This fork does not ship changes to
slicing behaviour: a model sliced here with the same settings must give the same result.
