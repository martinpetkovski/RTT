# RTT

A lightweight C++ project set up for Visual Studio and VS Code. This repo includes a Visual Studio solution (`RTT.sln`) and tasks for building the active file with MSVC (`cl.exe`) or LLVM (`clang++`) from VS Code.

## Prerequisites
- Windows 10/11
- Visual Studio 2019 or 2022 with "Desktop development with C++" workload
- Optional for VS Code builds: LLVM installed (for `clang++` task)
- VS Code (if you prefer building here) with the C/C++ extension

## Build and Run (Visual Studio)
1. Open `RTT.sln` in Visual Studio.
2. Choose a configuration: `Debug` or `Release` and `x64` platform.
3. Build: `Build > Build Solution` (or press `Ctrl+Shift+B`).
4. Run: `Debug > Start Without Debugging` (or press `Ctrl+F5`).

Artifacts are placed under `RTT/x64/(Debug|Release)/` per configuration.

## Build and Run (VS Code)
This workspace already has build tasks configured.

- Build with Clang (default task):
  - Press `Ctrl+Shift+B` and choose `C/C++: clang++.exe build active file`.
- Build with MSVC `cl.exe`:
  - Press `Ctrl+Shift+B` and choose `C/C++: cl.exe build active file`.

Notes:
- These tasks compile only the currently active file. For full-project builds, prefer opening `RTT.sln` in Visual Studio, or set up a CMake or full-project task.
- Output executable is placed next to the source file for these tasks.

## Build from Command Line (optional)
If you prefer command line builds:

- MSVC Developer Command Prompt:
  ```powershell
  Set-Location c:\Projects\RTT
  # Example: compile a single file
  cl.exe /Zi /EHsc /nologo Main.cpp /Fe:Main.exe
  .\Main.exe
  ```

- LLVM (if installed and on PATH):
  ```powershell
  Set-Location c:\Projects\RTT
  "C:\\Program Files\\LLVM\\bin\\clang++.exe" -g Main.cpp -o Main.exe
  .\Main.exe
  ```

## Project Structure
- `RTT.sln` / `RTT.vcxproj`: Visual Studio solution and project files
- `Main.cpp`: Example program entry source
- `rtt.h`: Project header(s)
- `RTT/` and `x64/`: Visual Studio output directories (ignored by Git)

## Usage
- Modify `Main.cpp` and headers under the project to implement your logic.
- Rebuild via Visual Studio or VS Code tasks.

## Contributing
- Standard GitHub flow: fork, feature branch, PR.

## License
- Licensed under the Zero-Clause BSD License (0BSD). See `LICENSE` for details.
