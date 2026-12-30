#include "ide/project_save.h"

#include <cstring>
#include <string_view>
#include <utility>

#include "app_data.h"
#include "ide/access.h"
#include "ide/entries.h"
#include "ide/page_writer.h"

namespace project {

using namespace access;
using Reason = Error::Reason;

SaveTarget CheckSavable() {
    const State state = GetState();
    if (state.debugging) {
        throw Error(Reason::kReadOnly, "IDE 正在调试运行，没有保存。请先结束运行，可以先用 debug 停止");
    }
    int file_type = 0;
    Protect("读取工程状态", [&] { file_type = Field<int>(kProject, kFileType); });
    if (file_type != 1) {
        // 其他类型保存时会打开页、弹消息框。
        throw Error(Reason::kUnsupported, "当前打开的不是普通源程序，不能用这个工具保存，请让用户自己保存");
    }
    if (state.path.empty()) {
        throw Error(Reason::kUnsupported,
                    "这个工程没有文件路径：从来没有保存过，或者打开时缺少易模块。没有保存。请让用户先在 IDE 里用“另存为”保存一次，以后就可以用这个工具了");
    }
    // 保存不会丢掉正在打的字，但会把打到一半的语句存进文件，主线程也要停一下。
    if (UndoPoint().typing()) {
        throw Error(Reason::kBusy, "用户正在编辑代码，没有保存。他停下 5 秒后就能保存，请过几秒再试");
    }
    return {state.path, state.modified, HasPassword(), GetIdentity()};
}

SaveOutcome Save(const SaveTarget& target) {
    constexpr int kSaveFile = 0x03010004;  // FN_SAVE_FILE，菜单“保存”用的也是它
    void* const errors = reinterpret_cast<void*>(ide_version::Moved(0x6761A0));
    constexpr std::size_t kErrorCount = 0x08;
    const SaveTarget now = CheckSavable();
    if (now.identity != target.identity || now.path != target.path) {
        throw Error(Reason::kBusy, "用户刚刚打开了别的工程，或者另存了，没有保存。请重新核对工程路径后再试");
    }
    SaveOutcome outcome{false, false, now.modified};
    Protect("保存工程", [&] {
        // 处理命令的函数不报告成败。它只在写成以后清掉“强制视为已修改”，所以先设上，再看有没有被清掉。
        int& forced = Field<int>(kProject, kForceModified);
        const int old_forced = std::exchange(forced, 1);
        const int old_errors = Field<int>(errors, kErrorCount);
        guard::Finally([&] { entries::RunHostCommand(kHost, kSaveFile, 0xF, nullptr, nullptr); },
                       [&] {
                           outcome.saved = forced == 0;
                           if (!outcome.saved) {
                               forced = old_forced;
                           }
                           const int added = Field<int>(errors, kErrorCount) - old_errors;
                           outcome.warned = outcome.saved && added > 0;
                           // 留着的话，IDE 一空闲就会弹出来。用户自己的操作留下的不动。
                           if (old_errors == 0 && added > 0) {
                               entries::ClearErrors(errors);
                           }
                           At<int>(kExporting) = 0;
                       });
    });
    return outcome;
}

void MarkModified() {
    CheckAccess();
    Protect("恢复修改标记", [] { Field<int>(kProject, kForceModified) = 1; });
}

// 有密码的工程文件：8 字节标记，32 字节由密码算出的校验，然后才是工程内容。标记后面全部加密，没加密时能认出内容的开头。
bool IsEncryptedFile(const std::filesystem::path& path) {
    constexpr std::string_view kMark("WTLE\1\0\0\0", 8);
    constexpr std::string_view kContent = "CNWTEPRG";
    constexpr std::size_t kBegin = 8 + 32;
    const std::string head = ReadFileBytes(path.wstring(), kBegin + kContent.size());
    return head.size() == kBegin + kContent.size() && head.starts_with(kMark) && !head.ends_with(kContent);
}

// 格式见 project.cpp 的 ImageSize。文件可能上百 MB，只读每一段的开头。
bool IsWholeFile(const std::filesystem::path& path, bool protected_by_password) {
    if (protected_by_password) {
        return IsEncryptedFile(path);
    }
    constexpr DWORD kSectionHead = 8 + 0x5C;
    constexpr std::uint32_t kSectionMark = 0x15117319;
    constexpr std::uint32_t kEndSection = 0x07007319;
    const HANDLE file = CreateFileW(path.c_str(), GENERIC_READ, FILE_SHARE_READ | FILE_SHARE_WRITE | FILE_SHARE_DELETE,
                                    nullptr, OPEN_EXISTING, 0, nullptr);
    if (file == INVALID_HANDLE_VALUE) {
        return false;
    }
    const auto read = [&](long long at, char* data, DWORD size) {
        OVERLAPPED where{};
        where.Offset = static_cast<DWORD>(at);
        where.OffsetHigh = static_cast<DWORD>(at >> 32);
        DWORD got = 0;
        return ReadFile(file, data, size, &got, &where) && got == size;
    };
    LARGE_INTEGER size{};
    char head[kSectionHead];
    bool whole = false;
    if (GetFileSizeEx(file, &size) && read(0, head, 8) && std::memcmp(head, "CNWTEPRG", 8) == 0) {
        long long at = 8;
        while (!whole && read(at, head, kSectionHead) && Field<std::uint32_t>(head, 0) == kSectionMark) {
            at += kSectionHead + static_cast<long long>(Field<std::uint32_t>(head, 8 + 0x30));
            if (at > size.QuadPart) {
                break;
            }
            whole = Field<std::uint32_t>(head, 8) == kEndSection && at == size.QuadPart;
        }
    }
    CloseHandle(file);
    return whole;
}

}  // namespace project
