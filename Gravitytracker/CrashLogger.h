#pragma once
#ifndef _WIN32
#error CrashLogger requires Windows.
#endif
#ifndef NOMINMAX
#define NOMINMAX
#endif
#include <windows.h>
#include <dbghelp.h>
#include <filesystem>
#include <fstream>
#include <sstream>
#include <iomanip>
#include <ctime>
#include <exception>
#include <string>
#include <mutex>
#include <vector>
#include <cstring>
#pragma comment(lib, "Dbghelp.lib")

class CrashLogger final {
public:
    using PanicSaveCallback = bool (*)(const std::filesystem::path&);
    static void SetPanicSaveCallback(PanicSaveCallback callback) noexcept {
        SaveCallback() = callback;
    }
    static void Install() noexcept {
        SetUnhandledExceptionFilter(&CrashLogger::UnhandledFilter);
    }

    // Call from catch blocks. This logs an exception, but cannot reconstruct
    // the original throw-site CPU context for a meaningful minidump.
    static void LogException(const char* context, const std::exception& e) noexcept {
        try { Append(std::string(context ? context : "C++ exception") + ": " + e.what()); }
        catch (...) {}
    }
    static void LogMessage(const std::string& message) noexcept {
        try { Append(message); }
        catch (...) {}
    }

private:
    static PanicSaveCallback& SaveCallback() noexcept {
        static PanicSaveCallback callback = nullptr;
        return callback;
    }
    static std::filesystem::path Directory() {
        std::wstring buffer(32768, L'\0');
        DWORD n = GetModuleFileNameW(nullptr, buffer.data(), static_cast<DWORD>(buffer.size()));
        if (n == 0 || n >= buffer.size()) return std::filesystem::current_path();
        buffer.resize(n);
        return std::filesystem::path(buffer).parent_path();
    }
    static std::mutex& Mutex() { static std::mutex m; return m; }
    static void Append(const std::string& message) {
        std::lock_guard<std::mutex> guard(Mutex());
        std::ofstream out(Directory() / L"crash.log", std::ios::app);
        if (!out) return;
        std::time_t now = std::time(nullptr);
        std::tm tm{};
        localtime_s(&tm, &now);
        out << "\n=== GravityTracker error ===\n"
            << std::put_time(&tm, "%Y-%m-%d %H:%M:%S") << "\n"
            << "Process: " << GetCurrentProcessId() << " Thread: " << GetCurrentThreadId() << "\n"
            << message << "\n";
        out.flush();
    }
    // Symbol resolution requires matching PDB files. StackWalk64 walks the
    // faulting thread from its saved CPU context, not the logger's stack.
    static std::string StackTrace(EXCEPTION_POINTERS* info) {
        if (!info || !info->ContextRecord) return "Stack trace unavailable (no context)\n";
        HANDLE process = GetCurrentProcess();
        HANDLE thread = GetCurrentThread();
        DWORD options = SymGetOptions();
        SymSetOptions(options | SYMOPT_LOAD_LINES | SYMOPT_UNDNAME | SYMOPT_DEFERRED_LOADS);
        if (!SymInitialize(process, nullptr, TRUE))
            return "Stack trace unavailable (SymInitialize failed)\n";
        std::ostringstream out;
        CONTEXT ctx = *info->ContextRecord;
        STACKFRAME64 frame{};
        DWORD machine = 0;
#if defined(_M_X64) || defined(__x86_64__)
        machine = IMAGE_FILE_MACHINE_AMD64;
        frame.AddrPC.Offset = ctx.Rip;
        frame.AddrFrame.Offset = ctx.Rbp;
        frame.AddrStack.Offset = ctx.Rsp;
#elif defined(_M_IX86) || defined(__i386__)
        machine = IMAGE_FILE_MACHINE_I386;
        frame.AddrPC.Offset = ctx.Eip;
        frame.AddrFrame.Offset = ctx.Ebp;
        frame.AddrStack.Offset = ctx.Esp;
#elif defined(_M_ARM64) || defined(__aarch64__)
        machine = IMAGE_FILE_MACHINE_ARM64;
        frame.AddrPC.Offset = ctx.Pc;
        frame.AddrFrame.Offset = ctx.Fp;
        frame.AddrStack.Offset = ctx.Sp;
#else
        SymCleanup(process);
        return "Stack trace unavailable (unsupported architecture)\n";
#endif
        frame.AddrPC.Mode = AddrModeFlat;
        frame.AddrFrame.Mode = AddrModeFlat;
        frame.AddrStack.Mode = AddrModeFlat;
        // Put the faulting instruction location at the top of the report.
        DWORD64 fault = reinterpret_cast<DWORD64>(info->ExceptionRecord->ExceptionAddress);
        char faultStorage[sizeof(SYMBOL_INFO) + MAX_SYM_NAME]{};
        auto* faultSymbol = reinterpret_cast<SYMBOL_INFO*>(faultStorage);
        faultSymbol->SizeOfStruct = sizeof(SYMBOL_INFO);
        faultSymbol->MaxNameLen = MAX_SYM_NAME;
        DWORD64 faultDisplacement = 0;
        IMAGEHLP_LINE64 faultLine{};
        faultLine.SizeOfStruct = sizeof(faultLine);
        DWORD faultLineDisplacement = 0;
        out << "Crash location:\n";
        out << "  Function: ";
        if (SymFromAddr(process, fault, &faultDisplacement, faultSymbol))
            out << faultSymbol->Name;
        else out << "unknown (symbols unavailable)";
        out << "\n";
        if (SymGetLineFromAddr64(process, fault, &faultLineDisplacement, &faultLine)) {
            out << "  File: " << faultLine.FileName << "\n";
            out << "  Line: " << faultLine.LineNumber << "\n";
        }
        else {
            out << "  File: unknown (matching PDB required)\n";
            out << "  Line: unknown (matching PDB required)\n";
        }
        out << "Stack trace (faulting thread):\n";
        for (int i = 0; i < 64; ++i) {
            DWORD64 address = frame.AddrPC.Offset;
            if (!address) break;
            char storage[sizeof(SYMBOL_INFO) + MAX_SYM_NAME]{};
            auto* symbol = reinterpret_cast<SYMBOL_INFO*>(storage);
            symbol->SizeOfStruct = sizeof(SYMBOL_INFO);
            symbol->MaxNameLen = MAX_SYM_NAME;
            DWORD64 displacement = 0;
            out << "  #" << std::dec << i << " 0x" << std::hex << address;
            if (SymFromAddr(process, address, &displacement, symbol))
                out << " " << symbol->Name << "+0x" << displacement;
            IMAGEHLP_LINE64 line{};
            line.SizeOfStruct = sizeof(line);
            DWORD lineDisplacement = 0;
            if (SymGetLineFromAddr64(process, address, &lineDisplacement, &line))
                out << " (" << line.FileName << ":" << std::dec << line.LineNumber << ")";
            out << "\n";
#if defined(_M_X64) || defined(__x86_64__)
            // Windows x64 unwind metadata handles leaf functions and builds
            // without frame pointers more reliably than an RBP-based walk.
            DWORD64 imageBase = 0;
            PRUNTIME_FUNCTION fn = RtlLookupFunctionEntry(ctx.Rip, &imageBase, nullptr);
            if (fn) {
                PVOID handlerData = nullptr;
                DWORD64 establisherFrame = 0;
                KNONVOLATILE_CONTEXT_POINTERS nv{};
                RtlVirtualUnwind(UNW_FLAG_NHANDLER, imageBase, ctx.Rip, fn,
                    &ctx, &handlerData, &establisherFrame, &nv);
            }
            else {
                // Leaf function: return address is at RSP. Read safely.
                DWORD64 returnAddress = 0;
                SIZE_T bytesRead = 0;
                if (!ReadProcessMemory(process, reinterpret_cast<LPCVOID>(ctx.Rsp),
                    &returnAddress, sizeof(returnAddress), &bytesRead) ||
                    bytesRead != sizeof(returnAddress)) break;
                ctx.Rsp += sizeof(returnAddress);
                ctx.Rip = returnAddress;
            }
            if (!ctx.Rip || ctx.Rip == address) break;
            frame.AddrPC.Offset = ctx.Rip;
#elif defined(_M_IX86) || defined(__i386__) || defined(_M_ARM64) || defined(__aarch64__)
            if (!StackWalk64(machine, process, thread, &frame, &ctx, nullptr,
                SymFunctionTableAccess64, SymGetModuleBase64, nullptr)) break;
            if (frame.AddrPC.Offset == address) break;
#endif
        }
        SymCleanup(process);
        return out.str();
    }
    static LONG WINAPI UnhandledFilter(EXCEPTION_POINTERS* info) noexcept {
        // Do not attempt to continue execution after a fatal exception.
        // Best effort only: corrupted heaps/stacks may prevent logging.
        try {
            const DWORD code = info && info->ExceptionRecord ? info->ExceptionRecord->ExceptionCode : 0;
            const void* address = info && info->ExceptionRecord ? info->ExceptionRecord->ExceptionAddress : nullptr;
            std::ostringstream text;
            text << "Unhandled SEH exception: 0x" << std::hex << std::uppercase << code
                << "\nAddress: " << address;
            const auto path = Directory() / L"crash.dmp";
            HANDLE file = CreateFileW(path.c_str(), GENERIC_WRITE, FILE_SHARE_READ, nullptr,
                CREATE_ALWAYS, FILE_ATTRIBUTE_NORMAL, nullptr);
            if (file != INVALID_HANDLE_VALUE) {
                MINIDUMP_EXCEPTION_INFORMATION details{};
                details.ThreadId = GetCurrentThreadId();
                details.ExceptionPointers = info;
                details.ClientPointers = FALSE;
                BOOL ok = MiniDumpWriteDump(GetCurrentProcess(), GetCurrentProcessId(), file,
                    static_cast<MINIDUMP_TYPE>(MiniDumpWithThreadInfo | MiniDumpWithUnloadedModules),
                    info ? &details : nullptr, nullptr, nullptr);
                DWORD error = ok ? ERROR_SUCCESS : GetLastError();
                CloseHandle(file);
                text << "\nDump: " << (ok ? "written" : "FAILED")
                    << " (Win32 error " << std::dec << error << ")";
            }
            else {
                text << "\nDump: FAILED to open file (Win32 error " << std::dec << GetLastError() << ")";
            }
            if (code == EXCEPTION_ACCESS_VIOLATION && info && info->ExceptionRecord &&
                info->ExceptionRecord->NumberParameters >= 2) {
                const auto* record = info->ExceptionRecord;
                ULONG_PTR op = record->ExceptionInformation[0];
                text << "\nAccess violation: " << (op == 0 ? "READ" : op == 1 ? "WRITE" : op == 8 ? "EXECUTE" : "UNKNOWN")
                    << " at 0x" << std::hex << record->ExceptionInformation[1];
            }
            text << "\n" << StackTrace(info);
            Append(text.str());
            // Best-effort panic save, only after dump and log are written.
            // The callback must avoid waiting on the crashing thread.
            if (auto callback = SaveCallback()) {
                try {
                    std::time_t now = std::time(nullptr);
                    std::tm local{};
                    localtime_s(&local, &now);
                    std::ostringstream stamp;
                    stamp << std::put_time(&local, "%Y-%m-%d_%H-%M-%S");
                    // Callback supplies song name and extension; this is the directory.
                    const auto destination = Directory() / stamp.str();
                    bool saved = callback(destination);
                    Append(saved ? "Panic save: completed" : "Panic save: FAILED");
                }
                catch (...) {
                    Append("Panic save: exception while saving");
                }
            }
        }
        catch (...) {}
        return EXCEPTION_EXECUTE_HANDLER;
    }
};
