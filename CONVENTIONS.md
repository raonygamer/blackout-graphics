# C++ conventions

Use C++23 for Blackout and its native mods.

| Construct | Convention | Example |
| --- | --- | --- |
| Namespace | Lowercase letters, no separators within a name | `blackout` |
| Class, struct, enum | PascalCase | `ModAPI`, `HUDRenderer` |
| Free function, including exported functions and anonymous-namespace helpers | PascalCase | `BlackoutLoad`, `FindSymbol` |
| Member function, including static member functions | camelCase | `registerHook`, `getUUID` |
| Public data member, including a function-pointer field | PascalCase | `ImageSHA1`, `RegisterHook` |
| Non-public instance data | `m_` followed by PascalCase | `m_ModID` |
| Static storage variables | `s_` followed by PascalCase | `s_ActiveHUD` |

Keep acronyms fully uppercase wherever they appear in identifiers and filenames. Examples include API, ABI, UUID, ID, HUD, GPU, DXR and FSR. Namespace names retain their lowercase spelling. Preserve externally specified spellings in third-party interfaces, serialized keys and generated code.

## Organization

Design around objects with clear responsibilities and ownership. Keep invariants, resource lifetimes and cleanup with the class that owns the state. Group related types in feature subfolders. Split independently changing responsibilities such as manifest parsing, dependency resolution, hook ownership and menu presentation into separate files.

Name C++ files after the principal type or responsibility using PascalCase and the extensions `.hpp` and `.cpp`. For example, a hook registry belongs in `src/mods/hooks/HookRegistry.hpp` and `HookRegistry.cpp`. Put declarations in the header and implementation in the source. Keep exported entry points small and delegate stateful work to the owning objects.

Publish SDK headers under `<blackout/*.hpp>`, for example `<blackout/ModAPI.hpp>`.
