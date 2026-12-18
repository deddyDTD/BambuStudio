# Security

An MCP server inside a slicer lets a program change print settings and, in later stages,
start a machine that heats and moves. The design treats that seriously.

## Threats considered

| Threat | Measure |
|---|---|
| Another program on the same computer calls the server | random token, loopback only, `Origin` check |
| A web page calls the server from the browser | `Origin` check, token never in a URL |
| The AI client is misled by text inside a model file or project | tools return file content as data; printer actions need confirmation in the window |
| Harmful settings or G-code (temperatures, custom start code) | values validated against the option limits; writing custom G-code is a separate permission |
| Reading or writing files outside the user's work | folder allow-list in Preferences |
| Leaking credentials | no tool returns tokens, access codes or account data; they are not logged |

## Reporting

Open a private security advisory on this repository ("Security" tab, "Report a
vulnerability"). Please do not open a public issue for a vulnerability.

Problems in Bambu Studio itself or in the network plugin belong to Bambu Lab and should be
reported to them.
