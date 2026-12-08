# GemOS Agent Guidelines

- Target toolchain: ESP-IDF v6.1.1 (`esp32s3`).
- `VERSION` at the repository root is the single source of truth for the firmware version (`PROJECT_VER`, `GEM_OS_VERSION`, `pack_uf2.py` UF2 tag, and GitHub Release tag `v<VERSION>`). Bump `VERSION` when cutting a new release.
- Whenever committing firmware changes (`main/`, `system_data/`, `CMakeLists.txt`, `partitions.csv`, `sdkconfig.defaults`, `VERSION`, or `pack_uf2.py`), always rebuild and regenerate the tracked UF2 image before committing:
  ```bash
  idf.py set-target esp32s3
  idf.py build
  python3 pack_uf2.py
  ```
- Stage and commit the updated `gem_os.uf2` at the repository root alongside your code changes.
- Merging or pushing an updated `gem_os.uf2` (or `VERSION`) to `main` automatically publishes a new GitHub Release (`v<VERSION>`) with `gem_os.uf2` attached via `.github/workflows/release.yml` (and can also be triggered manually with `workflow_dispatch`).
