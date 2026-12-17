libchdr for Coppermine
======================

Source: https://github.com/rtissera/libchdr at commit
72db197125ab29f1ef3bec4066884ec0e10851c8 (BSD-3-Clause, LICENSE.txt).

Kept: include/, src/ (without the micro-flac C++ backend), the LZMA decoder
(deps/lzma-26.02, public domain) and zstd's single-file decoder
(deps/zstd-1.6.0, BSD; built only when no system libzstd is found). zlib comes
from the system, as for the rest of Coppermine. meson.build is Coppermine's.

Used by block/chd.c, which reads Xbox discs stored as DVD CHDs.
