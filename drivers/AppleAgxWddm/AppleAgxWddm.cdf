; SPDX-License-Identifier: MIT
;
; Every file the INF's [SourceDisksFiles]/CopyFiles ships MUST be covered
; here: an INF that copies a file the catalogue does not cover fails package
; validation at install time. The render UMD, its renamed DXVK backend, and the
; D3DKMT Honeykrisp Vulkan ICD/manifest are one inseparable DriverStore bundle.
; AuroraD3D11_x86.dll does not exist yet and remains deliberately absent.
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
<HASH>AuroraD3D11Triton.dll=AuroraD3D11Triton.dll
<HASH>dxvk_d3d11.dll=dxvk_d3d11.dll
<HASH>dxvk_dxgi.dll=dxvk_dxgi.dll
<HASH>vulkan_asahi.dll=vulkan_asahi.dll
<HASH>asahi_d3dkmt_icd.json=asahi_d3dkmt_icd.json
