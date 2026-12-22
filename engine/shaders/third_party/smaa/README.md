SMAA 1x from [iryoku/smaa](https://github.com/iryoku/smaa/tree/71c806a838bdd7d517df19192a20f0c61b3ca29d).
See LICENSE.txt. AreaTex.h and SearchTex.h contain the upstream lookup tables.
The shader returns zero on empty edges so the result is independent of the engine's
attachment clear color. Trailing whitespace was removed. The binding and pass wrappers
are in ../../AntiAliasing.hlsl.
