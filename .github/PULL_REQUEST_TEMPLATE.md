## Summary

- What changed and why.

## Host verification

- [ ] `sh test/run-static-checks.sh`
- [ ] `meson test -C build-local --print-errorlogs`
- [ ] `meson test -C build-asan --print-errorlogs` (for lifetime, queue, or VA glue changes)
- [ ] `git diff --check`

## Target verification (if applicable)

- Target SoC & kernel:
- Resolved decoder / encoder nodes:
- Driver mode (`installed` or `build-tree`) & SHA-256:
- Boot ID (before / after):
- Gates / playback results (decoder name, decoded / dropped frames, `dmesg` clean):
- Known limits or untested paths:
