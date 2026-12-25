This project enables proper debugging of the embedded python used in Battlefield 2.
The original server embeds CPython 2.3.4. This debugger speaks the Debug Adapter Protocol (DAP) directly from C++ so it can stop during startup without installing Python debugging packages.

For this reason, I've created a custom dll which is injected into bf2 at startup which overwrites the standard Python initialize methods
present in dice_py.dll. Then the low level debugging capabilities of Python are used to start a debugger compatible with the Debugger Adapter Protocol used by Visual Studio Code.

The project is split into three subprojects:
- the debugger dll itself (bf2py-debug.dll)
- a bf2 simulator which simulates the bf2 startup sequence with the bf2py-debug.dll injected
- a launcher which starts the battlefield 2 server and injects the debugger dll

# Debug Battlefield 2 in VS Code

## One-time setup

1. Download `bf2-debug.zip` from [Releases](https://github.com/kr4uzi/bf2-debug/releases) and extract all four files into one folder.
2. Install Microsoft's [Python Debugger](https://marketplace.visualstudio.com/items?itemName=ms-python.debugpy) extension in VS Code. Open the `python` folder inside your BF2 server installation.
3. Open **Run and Debug** (`Ctrl+Shift+D`). Create a `launch.json` file or add a configuration to the existing one. Choose **Python Debugger** → **Remote Attach**, enter `127.0.0.1` and port `5678`, then save the file.

## Each debugging session

1. Double-click `launcher.exe` in the extracted folder. It starts `bf2_w32ded.exe` and waits for VS Code before running the first Python script.
2. Set a breakpoint in a BF2 script. In **Run and Debug**, select **Python Debugger: Remote Attach** and press **F5**.
3. VS Code stops at the start of the first script. Press **F5** again to continue to your breakpoint.

If the launcher cannot find the server, open PowerShell in the extracted folder and specify the directory containing `bf2_w32ded.exe`.

~~~powershell
.\launcher.exe "-bf2path=C:\Battlefield 2 Server"
~~~

# parameters
The launcher accepts the following parameters:
 - -bf2path=<path/to/bf2>
 - -inject=<path/to/dll>
 - everything else is forwarded to the server

The launcher has the following hierarchy when searching for the "bf2_w32ded.exe":
1. -bf2path parameter
2. current directory
3. Battlefield 2 Server installation (registry)
4. Battlefield 2 Client installation (registry)

In addition to searching for the BF2 path, the launcher will query the python version from dice_py.dll and will then inject a dll using the following name schema:\
bf2py{PY_VERSION}-debug.dll\
A explicit -inject of a dll that has this name-schema will disable this behavior.

# Windows builds

The launcher selects the debugger DLL for Python 2.3.4 or 2.7.18 based on your installed `dice_py.dll`. The bundled `debug-test.exe` targets original BF2 (2.3.4). The 2.7.18 simulator is available in the separate `bf2-debug-win32-python-2.7.18` Actions artifact.

The [Windows binaries workflow](https://github.com/kr4uzi/bf2-debug/actions/workflows/windows.yml) builds and packages both versions on pull requests, pushes to main, `v*` tags and manual runs. Publishing a release or prerelease with any tag name also runs the workflow and attaches `bf2-debug.zip` after the builds, simulator checks and dedicated server tests pass.

To add a missing ZIP to an existing release, select **Run workflow** on `main` and enter the exact release tag in `release_tag`. This builds the tagged source and preserves existing assets. Leave the field blank for a build without a release upload.

The build uses the matching upstream CPython headers and a small [import definition](ci/python-imports.def) for the Python symbols the projects use. The artifacts do not contain BF2 files or a replacement Python runtime. For local development, configure.ps1 continues to generate the import library from your installed DLL.

# development
Use ./configure.ps1 to initialize this project. It searches for the Battlefield 2 directory using the registry and the default installation paths and then extracts the python version of the dice-py.dll.\
The headers for the detected python version will be automatically downloaded (vanilla bf2 uses python v. 2.3.4).\
Note: You can to this process manually by editing the bf2.props file and installing the headers manually to python-x.x.x/

# testing
Run debug-test.exe from the server directory with the matching dice_py.dll available. Pass -once to initialize the host and admin module, run one update and shut down. A successful run returns 0. Initialization, update or shutdown failure returns 1. Omit -once to keep the normal update loop.

The Windows jobs run [tests/simulator.py](tests/simulator.py) with a temporary test mod. They check simulator exit codes, breakpoints, variables, Python stdout and stderr, `host.log`, disconnects, output delivery at shutdown and exit with an unresponsive client.

The dedicated server jobs use the [pinned bf2-python installer reader](https://github.com/kr4uzi/bf2-python/blob/1be818aae6be1a4a1ec9126856cdec085f730f4e/tests/originals.py) to download the BF2 1.5 unranked Windows server and verify SHA-256 hashes. Each job runs the simulator against its selected `dice_py.dll` and matching ZIP before launching the server. The 2.7.18 build also tests stock x86 CPython. The installer never runs. All original files stay out of the artifacts.

To repeat either test locally with Python 3, use the matching build artifact directory and an installed BF2 server or stock 32-bit CPython 2.7.18.

~~~powershell
python tests/simulator.py artifacts 'C:\Battlefield 2 Server'
python tests/simulator.py artifacts C:\Python27\python27.dll C:\Python27\Lib
~~~

### Dedicated server breakpoints

[tests/dedicated.py](tests/dedicated.py) starts the original BF2 1.5 `bf2_w32ded.exe` through the packaged launcher on loopback. CI tests the original DICE runtime and the [2.3.4 and 2.7.18 Release builds](https://github.com/kr4uzi/bf2-python/releases/tag/v.1.1.1). It checks the downloads against SHA-256 pins and uses a fresh temporary server directory for each run.

The test stops in the admin script during play on Strike at Karkand. The debugger resolves Windows short and long paths to the same source file. It reads the frame and calls the game API before and after 120 seconds without DAP traffic. It resumes for another 150 updates, disconnects at the second stop and checks that BF2 completes both callbacks and exits cleanly.

To try a longer pause on Windows, extract `bf2-debug.zip` into `artifacts` and run the following commands from this repository. Choose `original`, `2.3.4` or `2.7.18`. Set `BF2_SERVER_INSTALLER` to the pinned installer path to reuse a local download. Add `--simulator` when using the matching per-version Actions artifact to run both tests.

~~~powershell
git clone https://github.com/kr4uzi/bf2-python.git bf2-python
git -C bf2-python checkout --detach 1be818aae6be1a4a1ec9126856cdec085f730f4e
$env:PYTHONPATH = "$PWD/bf2-python/tests"
python tests/dedicated.py artifacts original --hold 600
~~~

The [output redirection tests](tests/output_redirect_test.cpp) run independently on Windows, Linux and macOS. The full debugger DLL targets Win32. The standalone test can be built and run with GCC 14.

~~~sh
g++ -std=c++23 -pthread -Idebug-dll debug-dll/output_redirect.cpp tests/output_redirect_test.cpp -o redirect-test
./redirect-test
~~~

# TODOs
- Unhandled exception stops are best effort. Python 2.3 reports a raise before matching the exception against individual except clauses.
- Hot reloading: reload(<module>) exists, and you could use this within the debugger

# FAQ
**Q**: How to add +mapList and other options to the startup?\
**A**: Pass them to launcher.exe. The simulator only accepts its own test options.

**Q**: Is the debugger compatible with my custom compiled dice-py.dll to run python 2.x.x?\
**A**: I've tested a custom built (see my other repository) with the latest python2 (2.7.18) and a dll for this version is contained in the release binaries.
