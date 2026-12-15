# Security policy

## Reporting a vulnerability
Please report privately through GitHub: the repository's **Security** tab, then **Report a vulnerability**
(private vulnerability reporting). Do not open a public issue for a security problem. A dedicated contact address is
pending (see `docs/OPEN_QUESTIONS.md` Q9).

Include the affected commit, what you observed and how to reproduce it **without attaching game data, firmware or
keys**. Reports that need those files will be answered with a request for hashes and a description only.

## Scope
In scope: code in this repository (tools, platform layer, renderer, CI workflows), for example memory-safety bugs in
file or save parsers, unsafe handling of user-supplied paths, or CI workflow injection.
Out of scope: the game itself, console firmware or the security of modified consoles, and anything about obtaining
game files, keys or firmware.

## Response
This is a volunteer project with no SLA. We aim to acknowledge a report within about 7 days and to coordinate a fix
and disclosure with you. These targets are a default, not a promise (see Q9).

## Supported versions
Only `main` is supported until a first release exists.
