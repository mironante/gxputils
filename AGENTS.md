# Working on gxputils

- Read README.md and ROADMAP.md first. Keep documented commands runnable and distinguish implemented features from proposals.
- Keep `gxp::core` portable C++20. Avoid filesystem, OS, graphics and compiler dependencies in the core. Support 32-bit ARM without requiring exceptions or RTTI.
- Read little-endian fields explicitly. Check offsets, counts and lengths before arithmetic or slicing. Document borrowed buffer lifetimes. Report unknown instructions instead of fabricating behavior.
- Keep `samples/` private and unchanged. Never stage, upload or distribute its contents. Public builds and tests must work without it. Use synthetic fixtures in CI and run optional local regressions when available. Never hardcode shader names or hashes in production logic.
- Run `cmake --preset desktop`, `cmake --build --preset desktop` and `ctest --preset desktop`. For core or Vita changes, also run the Vita preset in WSL as described in README.md. Report which targets were actually tested.
- For Vita integration, keep the GLSL and Cg examples equivalent. Include build steps, expected output and failure diagnostics. A successful ARM build alone does not verify rendering.
- Keep generated artifacts and personal paths out of Git. Review license compatibility before importing code or adding dependencies. Record pinned versions and attribution.
- Update format notes, tests and roadmap checkboxes when coverage changes.
