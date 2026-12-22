# Asset preview readers

Pinned official archives are fetched and SHA-256 checked by CMake. Sources live in the ignored build cache.
See [dependency policy](README.md) and the authoritative [registry](dependencies.json).

| Library | Pinned revision | Purpose |
|---|---|---|
| [ufbx](https://github.com/ufbx/ufbx) | v0.20.0, `a63ff0a47485328880b3300e7bcdf01413343a45` | FBX geometry, transforms, normals, UVs and material metadata |
| [miniz](https://github.com/richgel999/miniz) | 3.1.2, `77d0dce8627735138c51770d1799a1ef48f2117d` | Bounded DOCX/ZIP access and VFS asset pack compression |
| [pugixml](https://github.com/zeux/pugixml) | v1.15, `ee86beb30e4973f5feffe3ce63bfa4fbadf72f38` | Word OOXML paragraphs, headings and table text |

CMake generates `miniz_export.h` with the empty export annotation for this static build.
The engine does not extract packages to disk, execute scripts, or follow FBX external
file references. Model GPU resources remain owned by the existing preview renderer.
