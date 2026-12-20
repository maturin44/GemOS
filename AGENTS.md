# GemOS Agent Guidelines

- Target toolchain: ESP-IDF v6.1.1 (`esp32s3`).
- `VERSION` at the repository root is the single source of truth for the firmware version (`PROJECT_VER`, `GEM_OS_VERSION`, `pack_uf2.py` UF2 filename `gem_os_v<VERSION>.uf2` & tag, and GitHub Release tag `v<VERSION>`). Bump `VERSION` when cutting a new release.
- Whenever committing firmware changes (`main/`, `system_data/`, `CMakeLists.txt`, `partitions.csv`, `sdkconfig.defaults`, `VERSION`, or `pack_uf2.py`), always rebuild and regenerate the tracked UF2 image before committing:
  ```bash
  idf.py set-target esp32s3
  idf.py build
  python3 pack_uf2.py
  ```
- Stage and commit the updated `gem_os_v<VERSION>.uf2` at the repository root (removing any stale `gem_os*.uf2` files) alongside your code changes.
- Develop and test pre-release betas on the private `beta-remote` (`maturin44/GemOS-beta`, branch `beta`). Public `origin` (`maturin44/GemOS`, branch `main`) is PR-protected—promote releases to `main` via a Pull Request for owner review and merge.
- `README.md` does not need to be updated during beta iterations, but **must always be updated before opening a release PR to `main`**:
  - Keep **Highlights** near the top calling out the major new changes most interesting to everyday users in that release.
  - Maintain an overall **Features** section summarizing GEM OS's full feature set.
  - Include a **What's New in v`<VERSION>` (Technical Recap)** section below for deeper technical details of the release.
- Merging an updated `gem_os_v<VERSION>.uf2` and bumped `VERSION` into `main` automatically publishes a new GitHub Release (`v<VERSION>`) with `gem_os_v<VERSION>.uf2` attached via `.github/workflows/release.yml` (and can also be triggered manually with `workflow_dispatch`).
