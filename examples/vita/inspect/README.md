# GXP Inspector for Vita

This C++20 example calls the C99 library through `<gxp.h>`. It reads one file, writes a text report and exits without opening a graphics context.

## Build

From the repository root in WSL or Linux with VitaSDK installed, run

```sh
export VITASDK=/usr/local/vitasdk
export PATH="$VITASDK/bin:$PATH"
cmake --preset vita -DGXP_BUILD_VITA_SAMPLE=ON
cmake --build --preset vita
```

## Check a shader

1. Install `build/vita/gxp-inspect.vpk` (title ID `GXPI00001`).
2. Create `ux0:data/gxputils/` and copy a GXP 1.5 file there as `shader.gxp`. The inspector accepts files up to 1 MiB.
3. Launch **GXP Inspector**. Each run replaces `ux0:data/gxputils/report.txt`.
4. Compare the stage, primary and secondary instruction counts, and parameter names with `gxputils info` on the desktop. Names are limited to 128 bytes in the report.

If the report is missing, check that the directory exists and is writable. Input and parsing errors appear in the report. No shader binaries are included in the package.
