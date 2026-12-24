# Kagamian — OpenCode Plugin

Zero-dependency Node.js ESM plugin that drives the ESP32-P4X face display over
TCP JSON (`kagamian.local:5555`) in response to OpenCode lifecycle
events. Fails silently if the board is offline, and never emits speaker sound.

## Configuration

Override the board address via environment variables if mDNS is unavailable:

- `FACE_HOST` (default: `kagamian.local`)
- `FACE_PORT` (default: `5555`)

Registered in this repo's `opencode.json` alongside the MCP server
(`./tools/bin/face-mcp`, built with `make -C tools`).

## Event Mapping

| OpenCode event | Face action |
| --- | --- |
| `session.status` (`busy`/`retry`) | `mood thinking`, `express thinking` |
| `tool.execute.before` | gentle glance + `express curious` (2.5 s) |
| `tool.execute.after` (error) | `express confused` (3.0 s) |
| `permission.asked` | `express curious` (held) |
| `session.error` | `express sad` (4.0 s) |
| `session.idle` | `mood neutral`, `express happy` (2.2 s) |
