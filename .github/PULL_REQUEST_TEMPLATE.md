## Summary

<!-- Briefly describe what this PR changes and why. Reference any related GitHub Issues (e.g., Fixes #123). -->

## Test Environment

- **OS:**
- **Compiler & Preset:**
- **GPU & Driver:**
- **Vulkan SDK:**

## Verification Checklist

- [ ] Clean build passes with **0 warnings** (`cmake --preset <preset> && cmake --build --preset <preset>`).
- [ ] All relevant CTest suites pass with **0 Vulkan validation errors** (`ctest --preset <preset> --output-on-failure`).
- [ ] Any added or modified `.usda` scenes pass `usdchecker --strict` with **0 errors and 0 warnings**.
- [ ] All engine symbols remain inside `namespace usd_vk` with strict `<pxr/...>` / `<MaterialX*>` module boundaries preserved.
- [ ] Documentation (`README.md`, `docs/`, `CHANGELOG.md`) updated for any user-visible CLI, preset, build, or rendering changes.
- [ ] Strict **Implemented Today vs. `[TO-DO]`** documentation hygiene maintained (unimplemented capabilities remain tagged `[TO-DO]` with GitHub issue links; `docs/roadmap.md` updated when advancing or closing RFCs).
