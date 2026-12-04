#include "tsreplace_cli.h"

// CMake links the shared core, whose embedded build omits its own entry point.
int _tmain(int argc, const TCHAR** argv) {
    return runTSReplaceCLI(argc, argv);
}
