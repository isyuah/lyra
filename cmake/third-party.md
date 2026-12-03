# Lyra SDK third-party components

License and attribution files for bundled dependencies are installed alongside this notice. This notice does not grant a license for Lyra itself.

- Both SDKs include LLVM, Clang, and LLD (Apache-2.0 with LLVM exceptions), as well as libuv, jansson, llhttp, tomlc17, curl, c-ares, nghttp2, RE2, zlib, OpenSSL, utf8proc, Ada IDNA, Zstandard, libarchive, and Expat. Linux distributions' `copyright` files for shipped objects and libraries are in `host/`. Source builds that select BDWGC also include its library and license.
- The Windows SDK additionally includes LLVM-MinGW target libraries and headers, mingw-w64, and the Microsoft Visual C++ redistributable DLLs. LLVM and LLVM-MinGW license text is in `llvm-mingw/`; mingw-w64 notices are in `mingw-w64/`. The Microsoft DLLs are distributed subject to the applicable [Visual Studio redistribution terms](https://learn.microsoft.com/visualstudio/releases/2022/redistribution).
- The Linux SDK additionally includes the target linker inputs from glibc and GCC. Their distribution license and GCC Runtime Library Exception are recorded in the associated `host/` notices.
- The Windows runtime also includes IANA TZif files from the Python `tzdata` distribution. Their notices are in `tzdata/`.
- Text transcoding uses Unicode character mappings and ICU 77.1 converter data. The applicable notices are in `encoding-data/`.
