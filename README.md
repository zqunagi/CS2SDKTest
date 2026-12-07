# CS2SDKTest

Test plugin for [s2sdk-cs2](https://github.com/alliedmodders/s2sdk/tree/cs2).

## Run

Extract into `<server>/game/csgo`, then run:

Linux:

```bash
bash <server>/game/csgo/cs2sdktest/bin/cst_run.sh [options] [-- <extra cs2 arguments>]
```

Windows:

```bat
<server>\game\csgo\cs2sdktest\bin\cst_run.exe [options] [-- <extra cs2 arguments>]
```

## Build

Requires CMake >= 3.21 (`clang`/`gcc` + Ninja on Linux x64, Visual Studio 2022 on Windows x64).

Linux:

```bash
cmake --preset linux-x64-release
cmake --build --preset linux-x64-release
```

Windows:

```bat
cmake --preset windows-x64
cmake --build --preset windows-x64-release
```
