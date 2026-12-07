#include "app_container.h"
#include "platform.h"
#include <winsafer.h>
#include <iostream>

using namespace nskkzime::windows;
namespace {
void check(BOOL ok, const char* what) {
    if (!ok) throw std::runtime_error(std::string(what) + ": Win32 error " + std::to_string(GetLastError()));
}
NativeHandle normal_user_token() {
    SAFER_LEVEL_HANDLE level{};
    check(SaferCreateLevel(SAFER_SCOPEID_USER, SAFER_LEVELID_NORMALUSER, SAFER_LEVEL_OPEN, &level, nullptr),
          "create normal-user level");
    HANDLE raw{};
    const auto ok = SaferComputeTokenFromLevel(level, nullptr, &raw, 0, nullptr);
    const auto error = GetLastError();
    SaferCloseLevel(level);
    if (!ok) throw std::runtime_error("create normal-user token: Win32 error " + std::to_string(error));
    NativeHandle token(raw);
    BYTE sid[SECURITY_MAX_SID_SIZE]{};
    DWORD size = sizeof(sid);
    check(CreateWellKnownSid(WinMediumLabelSid, nullptr, sid, &size), "create medium integrity SID");
    TOKEN_MANDATORY_LABEL label{{sid, SE_GROUP_INTEGRITY}};
    check(SetTokenInformation(token.get(), TokenIntegrityLevel, &label, static_cast<DWORD>(sizeof(label)) + size),
          "set test token integrity");
    return token;
}
}
// Hosted Windows runners start as administrators. Exercise the desktop IME and its
// broker as the same user at medium integrity without changing the runner's token.
int wmain(int argc, wchar_t** argv) try {
    if (argc < 2) return 2;
    const auto integrity = process_identity().integrity;
    if (integrity < SECURITY_MANDATORY_MEDIUM_RID) throw std::runtime_error("expected a desktop test host");
    NativeHandle token;
    if (integrity > SECURITY_MANDATORY_MEDIUM_RID) token = normal_user_token();
    auto command = nskkzime::setup::quote(argv[1]);
    for (int i = 2; i < argc; ++i) command += L" " + nskkzime::setup::quote(argv[i]);
    STARTUPINFOW startup{};
    startup.cb = sizeof(startup);
    PROCESS_INFORMATION process{};
    check(CreateProcessAsUserW(token.valid() ? token.get() : nullptr, argv[1], command.data(),
                               nullptr, nullptr, TRUE, 0, nullptr, nullptr, &startup, &process), "launch test");
    NativeHandle child(process.hProcess), thread(process.hThread);
    check(WaitForSingleObject(child.get(), INFINITE) == WAIT_OBJECT_0, "wait for test");
    DWORD code{};
    check(GetExitCodeProcess(child.get(), &code), "read test result");
    return static_cast<int>(code);
} catch (const std::exception& error) {
    std::cerr << error.what() << '\n';
    return 1;
}
