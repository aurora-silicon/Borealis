; SPDX-License-Identifier: MIT
;
; The UMD DLLs are deliberately ABSENT from [CatalogFiles] while they do not
; exist. UserModeDriverName points into the driver store, so once AuroraD3D11.dll
; and AuroraD3D11_x86.dll are shipped they MUST be added here as well as to the
; INF's CopyFiles -- an INF that copies a file the catalogue does not cover
; fails package validation at install time.
[CatalogHeader]
Name=AppleAgxWddm.cat
ResultDir=.\
PublicVersion=0x00000001
CatalogVersion=2
HashAlgorithms=SHA256
EncodingType=0x00010001
CATATTR1=0x10010001:OSAttr:2:10.0_ARM64

[CatalogFiles]
<HASH>AppleAgxWddm.inf=AppleAgxWddm.inf
<HASH>AppleAgxWddm.sys=AppleAgxWddm.sys
