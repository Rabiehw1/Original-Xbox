# Standard XBE probe

This tiny homebrew tests the standard Xbox image base `0x00010000` and a
kernel import by ordinal. It prints `NXDK HOME BREW PASS` through
`xboxkrnl.exe` ordinal 8 (`DbgPrint`) and returns 0 to Coppermine.

Build it from a public XboxDev/nxdk checkout with a C++ compiler, Make,
Clang, `lld-link`, `llvm-dlltool` and Python 3 available. Use an MSYS2
shell on Windows.

```sh
export NXDK_DIR=/path/to/nxdk
make -C "$NXDK_DIR/tools/cxbe"
sh firmware/homebrew-nxdk/build.sh
```

The default output is `firmware/build/nxdk-probe/default.xbe`. Pass a
different directory as the script's sole argument. The script also emits
the input PE and the converter's layout report. Set `XBE_MODE=debug`
and choose a separate directory to test the debug address encoding.

The build uses nxdk's unmodified `cxbe` converter and
`lib/xboxkrnl/xboxkrnl.exe.def`. Verified with nxdk commit
[`fafbe41`](https://github.com/XboxDev/nxdk/commit/fafbe41b48fa00a31b79dd49ad1f86a30adcdd9e).
