## What and why
<!-- One concern per PR. Link the issue or ADR. -->

## Verification
<!-- Tests run, commands, results. Say what is unverified. -->

## No-game-data checklist (required)
- [ ] I ran `scripts/check-no-game-data.sh` and it passed.
- [ ] This PR contains no disc image, `.xbe`, extracted asset, audio/video, texture, generated code from the game, shader cache, save file, firmware or key.
- [ ] Tests and fixtures are synthetic; none contain bytes copied from the game.
- [ ] Any hash or size I included identifies a file only; no content derived from the game.
- [ ] Any reused third-party code has a compatible licence and is recorded in `docs/ATTRIBUTION.md`.
- [ ] Every commit has a `Signed-off-by` line (`git commit -s`).
- [ ] This PR adds no instructions for modifying a console or defeating copy protection.
