// Include the implementation to retain the same Writer reference as a call
// paused between find() and acquiring apiMutex. No production timing hooks.
#include "../src/plugin.cpp"
#include <condition_variable>
#include <iostream>

#ifdef _WIN32
// Settings UI is unrelated to this API lifetime test.
namespace tsr { void showSettingsDialog(HWND) {} }
#endif

int main() {
    DWORD id = 0, other = 0;
    if (!CreateCtrl(&id) || !CreateCtrl(&other)) return 1;
    auto retained = tsr::find(id);
    std::mutex mutex;
    std::condition_variable changed;
    bool found = false, resume = false, operationCalled = false;
    BOOL result = TRUE;
    std::thread pending([&] {
        {
            std::unique_lock<std::mutex> lock(mutex);
            found = true;
            changed.notify_all();
            changed.wait(lock, [&] { return resume; });
        }
        result = tsr::callWriter(retained, [&](tsr::Writer&) {
            operationCalled = true;
            return true;
        });
    });
    {
        std::unique_lock<std::mutex> lock(mutex);
        changed.wait(lock, [&] { return found; });
    }
    const bool removed = DeleteCtrl(id) != FALSE;
    {
        std::lock_guard<std::mutex> lock(mutex);
        resume = true;
    }
    changed.notify_all();
    pending.join();
    DWORD length = 0;
    const bool invalid = !GetSaveFilePath(id, nullptr, &length) && !DeleteCtrl(id);
    const bool otherWorks = GetSaveFilePath(other, nullptr, &length) && length == 1 && DeleteCtrl(other);
    if (!removed || result || operationCalled || !invalid || !otherWorks) {
        std::cerr << "FAIL: a retained control must not accept operations after deletion\n";
        return 1;
    }
    std::cout << "PASS: pending call rejected after DeleteCtrl; other control unaffected\n";
    return 0;
}
