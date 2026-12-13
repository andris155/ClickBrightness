# Workspace Rules
- Never run `build-portable*.bat` or `build-installer*.bat` unless requested.
- Verify changes with incremental x64 builds only (`build.bat Release --no-pause`); skip `build-arm64.bat` unless requested.
- Skip `nuget.exe restore` / `/restore` unless `packages/` is missing or `packages.config` / `<PackageReference>` changed.
- Pass `--clean` only after `.idl` changes or stale `Generated Files/` build errors.
- Always update all language/localization files whenever new UI strings or texts are added or changed.
