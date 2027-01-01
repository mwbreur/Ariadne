# Security Policy

Ariadne is a native agent runtime that can execute shell commands, access
files, connect to inference endpoints, and discover or invoke MCP tools.
These capabilities are powerful and must be treated as security-sensitive.

## Supported versions

Please report issues against the latest published release or the latest
commit on the default branch. Older snapshots may not receive fixes.

## Reporting a vulnerability

Report suspected vulnerabilities privately through
[GitHub Private Vulnerability Reporting](https://github.com/mwbreur/Ariadne/security/advisories/new).

Do not open a public issue containing exploit details, API keys, tokens,
passwords, private prompts, hostnames, or filesystem paths. If private
reporting is unavailable, open an issue asking for a private channel without
including technical details.

Include the affected version/commit, platform, relevant configuration with
secrets removed, the execution surface (tools, MCP, filesystem, shell,
inference transport, or context storage), reproduction steps, expected and
actual behaviour, and impact.

## Safe testing

- Run tests in a disposable account, workspace, or virtual machine.
- Do not connect test builds to production credentials or sensitive data.
- Treat MCP servers, tool output, model output, and imported skills as
  untrusted unless explicitly reviewed.
- Do not test against systems or accounts you do not own or have permission
  to assess.
- Report unexpected privilege escalation, command execution, path traversal,
  secret exposure, and unsafe tool-boundary bypasses.

## Response

This is an independently maintained project with best-effort response. There
is no bug-bounty programme or guaranteed response time. Valid reports will be
acknowledged when practical and disclosure coordinated after a fix or
mitigation is available.