# Repository guidance

## Build and tests

- Initialize `third-party/lizardbyte-common` recursively before building tests or the optional KWin bridge.
- Use build directories prefixed with `cmake-build-`. Run tests with CTest. The GoogleTest executable is
  `test_libvirtualdisplay` in the build's `tests` directory, with a configuration subdirectory for multi-config builds.
- Use MSYS2 UCRT64 for normal Windows builds. On Windows, prefix UCRT64 commands with
  `C:\msys64\msys2_shell.cmd -defterm -here -no-start -ucrt64 -c`. Use MSVC and the WDK for the Windows driver package.
- Use `<lizardbyte/common/testing.h>` for GoogleTest and the shared fixtures. Add regression tests for changes in behavior
  and aim for full coverage of changed code. Standalone GNU test builds enable coverage automatically.

## Style and workflows

- Keep public APIs and driver behavior independent of host applications. Document the requirements of optional integrations.
- Use `libvirtualdisplay` for the project and library, `virtualdisplay` for command and Linux component names, and
  **LizardByte Virtual Display** for the Windows product. Use `LizardByte VD` as the short default EDID monitor name.
- Follow the repository's clang-format configuration. The VKMS-derived subtree follows the upstream kernel configuration.
- Document new and changed C/C++ APIs with Doxygen comments. Keep platform-specific tests under the applicable guards.
- Pin external GitHub Actions to full commit hashes. Declare empty workflow permissions and grant required permissions
  per job. Keep the centrally managed workflows synchronized with LizardByte's templates.
- Use the LizardByte pull request template and report the validation performed.
