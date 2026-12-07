# GemOS Agent Guidelines

- Target toolchain: ESP-IDF v6.1.1 (`esp32s3`).
- Whenever committing firmware changes (`main/`, `CMakeLists.txt`, `partitions.csv`, `sdkconfig.defaults`, or `pack_uf2.py`), always rebuild and regenerate the tracked UF2 image before committing:
  ```bash
  idf.py set-target esp32s3
  idf.py build
  python3 pack_uf2.py
  ```
- Stage and commit the updated `gem_os.uf2` at the repository root alongside your code changes.
