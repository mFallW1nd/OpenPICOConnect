## Summary

<!-- Concise summary of what this PR changes and why. -->

## Related Issue

<!-- Closes #123 (if applicable) -->

## Verification Checklist

- [ ] **Clean-Room & License Gate:** Zero proprietary binaries/DMG/ASAR artifacts and zero static GPL/AGPL/LGPL dependencies (`./scripts/lint.sh` passes with 0 failures).
- [ ] **C++ Build & Tests:** Clean build with `-Werror` and passing `ctest` (Debug + ASan/UBSan / TSan where applicable).
- [ ] **UI Gate (if touching `ui/**`):** `pnpm typecheck && pnpm lint && pnpm format:check && pnpm test && pnpm build` pass with 0 warnings.
- [ ] **QG-6 Visual Gate (if touching `ui/**` or `apps/desktop_shell` chrome):** Visually inspected `990×600@2x` Headless Chrome screenshots across affected views (light & dark), `0` raw `<select>`/`<input type="range">`, single-titlebar `hasCustomTitlebar` verified.
- [ ] **Docs & Pitfalls:** Updated `docs/PITFALLS_AND_GOTCHAS.md` / `docs/kb/` if a new platform or protocol behavior was discovered.

## Test Evidence

<!-- Paste concise test counts, benchmark numbers, or screenshot links below. -->
