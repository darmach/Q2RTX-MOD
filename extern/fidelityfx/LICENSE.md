# AMD FidelityFX / FSR SDK headers

From https://github.com/GPUOpen-LibrariesAndSDKs/FidelityFX-SDK tag v2.4.0, `Kits/FidelityFX/api/include`,
`denoisers/include` and `upscalers/include`, unmodified, in the SDK's own layout (its headers include each other by relative path). Listed in the SDK's docs/license.md under the MIT licence below.
The runtime DLLs (amd_fidelityfx_loader_dx12.dll, amd_fidelityfx_denoiser_dx12.dll, amd_fidelityfx_upscaler_dx12.dll)
are NOT in this repository; the game loads them at run time from next to q2rtx.exe if present.

Copyright (C)  Advanced Micro Devices, Inc. All rights reserved. 

Permission is hereby granted, free of charge, to any person obtaining a copy of this software and associated documentation files (the “Software”), to deal in the Software without restriction, including without limitation the rights to use, copy, modify, merge, publish, distribute, sublicense, and/or sell copies of the Software, and to permit persons to whom the Software is furnished to do so, subject to the following conditions: 

The above copyright notice and this permission notice shall be included in all copies or substantial portions of the Software. 

THE SOFTWARE IS PROVIDED “AS IS”, WITHOUT WARRANTY OF ANY KIND, EXPRESS OR IMPLIED, INCLUDING BUT NOT LIMITED TO THE WARRANTIES OF MERCHANTABILITY, FITNESS FOR A PARTICULAR PURPOSE AND NONINFRINGEMENT. IN NO EVENT SHALL THE AUTHORS OR COPYRIGHT HOLDERS BE LIABLE FOR ANY CLAIM, DAMAGES OR OTHER LIABILITY, WHETHER IN AN ACTION OF CONTRACT, TORT OR OTHERWISE, ARISING FROM, OUT OF OR IN CONNECTION WITH THE SOFTWARE OR THE USE OR OTHER DEALINGS IN THE SOFTWARE. 