# libchdr (https://github.com/rtissera/libchdr, BSD-3-Clause), vendored for
# Coppermine's CHD disc images (block/chd.c). Read-only; system zlib, bundled
# zstd (decompression only) and LZMA decoder, dr_flac for FLAC.
project('libchdr', 'c', license: 'BSD-3-Clause', default_options: ['c_std=gnu11'])

zlib = dependency('zlib')
# QEMU may already link libzstd; use it then, so its symbols are not defined twice.
zstd = dependency('libzstd', required: false, method: 'pkg-config')
chdr_args = ['-DCHDR_SYSTEM_ZLIB', '-DWANT_RAW_DATA_SECTOR=0', '-DWANT_SUBCODE=0', '-w']
deps = [zlib]
if zstd.found()
  chdr_args += '-DCHDR_SYSTEM_ZSTD'
  deps += zstd
else
  chdr_args += ['-DZSTD_DISABLE_ASM']
endif
chdr_src = files(
  'src/libchdr_bitstream.c', 'src/libchdr_cdrom.c', 'src/libchdr_chd.c',
  'src/libchdr_codec_avhuff.c', 'src/libchdr_codec_cdfl.c', 'src/libchdr_codec_cdlz.c',
  'src/libchdr_codec_cdzl.c', 'src/libchdr_codec_cdzs.c', 'src/libchdr_codec_flac.c',
  'src/libchdr_codec_huff.c', 'src/libchdr_codec_lzma.c', 'src/libchdr_codec_zlib.c',
  'src/libchdr_codec_zstd.c', 'src/libchdr_flac.c', 'src/libchdr_huffman.c',
  'deps/lzma-26.02/src/LzmaDec.c')
if not zstd.found()
  chdr_src += files('deps/zstd-1.6.0/zstddeclib.c')
endif
libchdr_lib = static_library('chdr', chdr_src, c_args: chdr_args,
                             include_directories: include_directories('include'),
                             dependencies: deps, pic: true)
libchdr_dep = declare_dependency(link_with: libchdr_lib, dependencies: deps,
                                 include_directories: include_directories('include'))
