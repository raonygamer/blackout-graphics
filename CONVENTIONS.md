# C++ conventions

Use C++23 for Blackout and its native mods.

| Construct | Convention | Example |
| --- | --- | --- |
| Namespace | Lowercase letters, no separators within a name | `blackout` |
| Class, struct, enum | PascalCase | `ModAPI`, `HUDRenderer` |
| Freestanding function with a plain, unqualified name declared directly in the global namespace | PascalCase | `::BlackoutLoad` |
| Free function in a named or anonymous namespace, including helpers with internal linkage | camelCase | `blackout::registerGuestCallback`, `findSymbol` |
| Member function, including static member functions | camelCase | `registerHook`, `getUUID` |
| Public data member, including static members and function-pointer fields | PascalCase | `ImageSHA1`, `RegisterHook` |
| Non-public instance data | `m_` followed by PascalCase | `m_ModID` |
| Non-public static members and internal variables with static storage | `s_` followed by PascalCase | `s_ActiveHUD` |

Reserve PascalCase function names for plain freestanding functions in the global namespace. Determine scope at the declaration, even when a call site uses an unqualified name. Constructors, destructors, operators and externally mandated entry point spellings retain their language or ABI names.

Expose callable SDK operations as camelCase member functions. Keep the underlying public ABI callback fields PascalCase. Call the member functions from mod and host code.

Keep acronyms fully uppercase wherever they appear in identifiers and filenames. Examples include API, ABI, UUID, ID, HUD, GPU, DXR and FSR. Namespace names retain their lowercase spelling. Preserve externally specified spellings in third-party interfaces, serialized keys and generated code.

## JSON

Use lowercase `snake_case` for project-defined JSON property names, including acronyms. For example, use `always_active` and `image_sha1`. Preserve published field names when reading existing schemas and follow the required spelling in third-party schemas.

## Organization

Design around objects with clear responsibilities and ownership. Keep invariants, resource lifetimes and cleanup with the class that owns the state. Group related types in feature subfolders. Split independently changing responsibilities such as manifest parsing, dependency resolution, hook ownership and menu presentation into separate files.

Name C++ files after the principal type or responsibility using PascalCase and the extensions `.hpp` and `.cpp`. For example, a hook registry belongs in `src/mods/hooks/HookRegistry.hpp` and `HookRegistry.cpp`. Put declarations in the header and implementation in the source. Keep exported entry points small and delegate stateful work to the owning objects.

Publish SDK headers under `<blackout/*.hpp>`, for example `<blackout/ModAPI.hpp>`.

## Game memory layouts

Model game state with named types. Put verified guest globals on their owning type, for example `Game::CurrentDifficulty` for a public field. Represent object fields with fixed-width members, guest pointers and explicit padding. Keep address calculations inside the layout or ABI adapter that owns them. Call sites should use the named field or accessor.

Where original symbols are missing, use a descriptive name supported by observed behavior. Leave unknown regions as padding. Record the executable revision or evidence for inferred layouts, and check field offsets and structure sizes at compile time where known.

## Formatting

Format project C and C++ sources with clang-format 23.1.5 and the repository’s `.clang-format`. Run `bash tools/format.sh --write` to format the working tree and `bash tools/format.sh --check` to run the same check as CI.
