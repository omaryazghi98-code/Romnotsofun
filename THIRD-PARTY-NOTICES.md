# Third-party notices

The PS5 ELF statically links the following upstream compression/archive libraries from the pinned PacBrew v0.41.1 PS5 ports bundle. The project itself remains under the MIT License.

| Library | Version | License | Upstream |
|---|---:|---|---|
| libarchive | 3.7.4 | BSD 2-Clause-style license with file-specific notices | https://github.com/libarchive/libarchive |
| zlib | 1.3.2 | zlib License | https://github.com/madler/zlib |
| bzip2 / libbz2 | 1.0.8 | BSD-style license | https://sourceware.org/bzip2/ |
| XZ Utils / liblzma | 5.4.6 | liblzma is public domain in this release | https://github.com/tukaani-project/xz |
| Zstandard / libzstd | 1.5.6 | BSD-3-Clause or GPL-2.0-only (dual licensed) | https://github.com/facebook/zstd |

The corresponding upstream license/notice texts are reproduced in `LICENSES/` where available. The libarchive COPYING file explains that some individual source files carry additional notices; those file-specific terms remain controlling. The binaries are linked from the unmodified PacBrew static ports; no upstream library source is vendored in this repository.

PacBrew bundle: https://github.com/ps5-payload-dev/pacbrew-repo/releases/tag/v0.41.1
