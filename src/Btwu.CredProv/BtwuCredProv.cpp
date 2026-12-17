// KineWinUnlock credential provider for Windows.
//
// Replaces the "type your PIN" step at the lock screen with "the paired Bluetooth keyboard is
// connected". Registered as a credential provider, it runs inside LogonUI as SYSTEM.
//
// Design rules, in order of importance:
//   1. Never break normal sign-in. Every failure path returns an error and shows nothing; the
//      built-in providers (PIN / password / fingerprint) stay untouched and usable. There is no
//      scenario in which this DLL can prevent a user from signing in.
//   2. When the trigger device is absent, this provider reports zero credentials and is invisible.
//   3. Only when the agent says "device present AND state is fresh" does it offer one credential
//      that Windows may use to unlock automatically.
//   4. Unlock only, in the sense that actually matters: this can never sign a user in from a real
//      logon screen, and can never silently approve a UAC prompt. Two things follow from the Windows
//      10/11 platform change described below: CPUS_LOGON is accepted (it IS the lock screen now), but
//      only after proving the current session already has a signed-in user, and CPUS_CREDUI is
//      refused unconditionally.
//
// WHY BOTH UNLOCK SCENARIOS ARE ACCEPTED
// --------------------------------------
// Before Windows 10 the lock screen arrived as CPUS_UNLOCK_WORKSTATION (2) and the logon screen as
// CPUS_LOGON (1), so "unlock only" was a one-line scenario test. Windows 10 merged the two: any user
// can sign in from a locked machine without tearing down the current session, so LogonUI now
// reports CPUS_LOGON for a lock screen too. Microsoft's documentation says so outright, and adds
// that a provider "should be robust enough to create the appropriate credential structure based on
// the scenario given to it".
//
// The consequence of ignoring that is invisible: the provider is simply never asked for a credential
// at the lock screen, and the user keeps typing a PIN with no error anywhere. That is exactly the
// bug this file shipped with - credprov.log contained only
//
//     LogonUI.exe pid=41356 SetUsageScenario(1)
//
// and nothing else, ever. The fix is the documented discriminator: ask whether a user is signed in to
// this session (Btwu::QuerySessionUser). Lock screen -> yes -> treat it as an unlock. Fresh boot or
// post-sign-out logon screen -> no -> refuse, exactly as before.
//
// The credential comes from %ProgramData%\BtwuUnlock\cred.bin (DPAPI machine scope + fixed entropy).

#define WIN32_LEAN_AND_MEAN
#include <windows.h>
#include <credentialprovider.h>
#include <ntsecapi.h>
#include <shlwapi.h>
#include <shlguid.h>
#include <memory>
#include "TileLogo.h"
#include <wincrypt.h>
#include <dpapi.h>

#include <cstdarg>
#include <exception>
#include <string>
#include <utility>
#include <vector>

#include "PresenceState.h"

#pragma comment(lib, "ole32.lib")
#pragma comment(lib, "oleaut32.lib")
#pragma comment(lib, "advapi32.lib")
#pragma comment(lib, "crypt32.lib")
#pragma comment(lib, "secur32.lib")
#pragma comment(lib, "shlwapi.lib")
#pragma comment(lib, "user32.lib")

// {B7C4E1A2-3D58-4F61-8A9E-2C7B5D40E913} - must match Btwu.Core.Registration.ProviderClsid.
static const CLSID CLSID_BtwuCredProv =
{ 0xb7c4e1a2, 0x3d58, 0x4f61, { 0x8a, 0x9e, 0x2c, 0x7b, 0x5d, 0x40, 0xe9, 0x13 } };

namespace
{
    LONG g_referenceCount = 0;
    LONG g_serverLocks = 0;

    // Non-zero once the presence watcher's thread has been created. It is a plain flag rather than a
    // query into the watcher singleton on purpose: DllCanUnloadNow runs on every CoFreeUnusedLibraries
    // and must not construct anything or touch the disk.
    LONG g_watcherThreads = 0;

    bool WatcherThreadAlive()
    {
        return InterlockedCompareExchange(&g_watcherThreads, 0, 0) != 0;
    }

    // A failed logon attempt suppresses auto-unlock for a while; without this a wrong stored
    // password would be retried on every single lock and could lock the account out.
    constexpr long long kFailureSuppressionSeconds = 120;

    // A C++ exception must never cross a COM boundary, and must never unwind out of a worker thread -
    // the first hands garbage to LogonUI, the second calls std::terminate and takes the sign-in UI down
    // with it. Allocation is the only realistic source here (the credential lives in std::wstring and
    // std::vector inside a SYSTEM process), and the correct response to every one of them is the same:
    // offer nothing, leave the built-in providers alone, let the user type their password.
#define BTWU_COM_GUARD(body)                                       \
        try { body }                                               \
        catch (const std::exception& error) {                      \
            LogLine(L"%s: %S", __FUNCTIONW__, error.what());       \
            return E_FAIL;                                         \
        }                                                          \
        catch (...) {                                              \
            LogLine(L"%s: unknown exception", __FUNCTIONW__);      \
            return E_FAIL;                                         \
        }

    // ------------------------------------------------------------------------------- logging

    // Same rotation policy as Btwu.Core.Log. Without it this file grows for as long as the machine
    // keeps locking - it is written by every LogonUI instance, so nothing else would ever bound it.
    constexpr long long kMaxLogBytes = 2LL * 1024 * 1024;

    // Logs are UTF-8, like Btwu.Core.Log writes and like everything else in this repo. Builds before
    // 2026-10-14 wrote this file as BOM-less UTF-16LE (wcslen * sizeof(wchar_t) straight to
    // WriteFile), which no ordinary tool can read: `type`, `tail`, `grep` and the editor all show a
    // NUL-interleaved mess, and the missing BOM defeats automatic detection too. That defect cost
    // real diagnosis time, so an old-format file is migrated out of the way once per process.
    std::string WideToUtf8(const std::wstring& text)
    {
        if (text.empty()) return {};
        const int size = WideCharToMultiByte(CP_UTF8, 0, text.c_str(), static_cast<int>(text.size()),
                                             nullptr, 0, nullptr, nullptr);
        if (size <= 0) return {};
        std::string result(static_cast<size_t>(size), '\0');
        // &result[0], not result.data(): under the standard this project compiles with, data() still
        // returns const char* and cannot be an output buffer.
        WideCharToMultiByte(CP_UTF8, 0, text.c_str(), static_cast<int>(text.size()),
                            &result[0], size, nullptr, nullptr);
        return result;
    }

    // A UTF-16LE ASCII character is followed by a NUL byte; valid UTF-8 text never looks like that at
    // offset 0..1. Runs at most once per process - checking it per log line would mean a file open
    // per line for a condition that can only ever be true on the first line after an upgrade.
    bool IsLegacyUtf16Log(const std::wstring& path)
    {
        const HANDLE file = CreateFileW(path.c_str(), GENERIC_READ, FILE_SHARE_READ | FILE_SHARE_WRITE,
                                        nullptr, OPEN_EXISTING, FILE_ATTRIBUTE_NORMAL, nullptr);
        if (file == INVALID_HANDLE_VALUE) return false;

        unsigned char head[2]{};
        DWORD read = 0;
        const BOOL ok = ReadFile(file, head, 2, &read, nullptr);
        CloseHandle(file);
        return ok != FALSE && read == 2 && head[0] != 0 && head[1] == 0;
    }

    bool ShouldMigrateLegacyLog(const std::wstring& path)
    {
        static bool checked = false;
        if (checked) return false;
        checked = true;
        return IsLegacyUtf16Log(path);
    }

    void RotateLogIfNeeded(const std::wstring& path)
    {
        WIN32_FILE_ATTRIBUTE_DATA info{};
        if (!GetFileAttributesExW(path.c_str(), GetFileExInfoStandard, &info)) return;

        const long long size = (static_cast<long long>(info.nFileSizeHigh) << 32)
                             | static_cast<long long>(info.nFileSizeLow);
        if (size < kMaxLogBytes && !ShouldMigrateLegacyLog(path)) return;

        // Best effort only. If this fails (ACL, sharing) the log keeps growing, which is strictly
        // better than failing a credential provider call over a diagnostic file.
        MoveFileExW(path.c_str(), (path + L".1").c_str(), MOVEFILE_REPLACE_EXISTING);
    }

    // This file is the only diagnostic channel inside LogonUI - there is no console to attach to.
    // Every line carries the hosting process, because this DLL is loaded by more than one host
    // (LogonUI.exe, CredentialUIBroker.exe, the test harness) and "which one called me, with which
    // scenario" is the first question any credential provider bug starts with.
    void LogLine(const wchar_t* format, ...)
    {
        wchar_t message[512]{};
        va_list args;
        va_start(args, format);
        _vsnwprintf_s(message, _TRUNCATE, format, args);
        va_end(args);

        SYSTEMTIME st{};
        GetLocalTime(&st);

        wchar_t exePath[MAX_PATH]{};
        GetModuleFileNameW(nullptr, exePath, MAX_PATH);
        const wchar_t* exeName = wcsrchr(exePath, L'\\');
        exeName = exeName ? exeName + 1 : exePath;

        wchar_t line[1024]{};
        _snwprintf_s(line, _TRUNCATE, L"%04u-%02u-%02u %02u:%02u:%02u [credprov] %s pid=%lu %s\r\n",
                     st.wYear, st.wMonth, st.wDay, st.wHour, st.wMinute, st.wSecond,
                     exeName, GetCurrentProcessId(), message);

        const std::wstring path = Btwu::LogFilePath();
        RotateLogIfNeeded(path);

        const HANDLE file = CreateFileW(path.c_str(), FILE_APPEND_DATA,
                                        FILE_SHARE_READ | FILE_SHARE_WRITE, nullptr,
                                        OPEN_ALWAYS, FILE_ATTRIBUTE_NORMAL, nullptr);
        if (file == INVALID_HANDLE_VALUE) return;

        const std::string utf8 = WideToUtf8(line);
        if (!utf8.empty())
        {
            DWORD written = 0;
            WriteFile(file, utf8.data(), static_cast<DWORD>(utf8.size()), &written, nullptr);
        }
        CloseHandle(file);
    }

    // ------------------------------------------------------------------------ credential store

    struct StoredCredential
    {
        std::wstring User;
        std::wstring Domain;
        std::wstring Password;
        std::wstring Sid;

        ~StoredCredential()
        {
            if (!Password.empty()) SecureZeroMemory(&Password[0], Password.size() * sizeof(wchar_t));
        }
    };

    struct Plaintext
    {
        DATA_BLOB Data{};
        ~Plaintext()
        {
            if (Data.pbData)
            {
                SecureZeroMemory(Data.pbData, Data.cbData);
                LocalFree(Data.pbData);
            }
        }
    };

    bool DpapiUnprotect(const std::vector<BYTE>& input, DATA_BLOB& output)
    {
        // Must match Btwu.Core.CredentialStore.Entropy.
        static const char kEntropyText[] = "Btwu.v1.credential";

        DATA_BLOB inBlob{};
        inBlob.cbData = static_cast<DWORD>(input.size());
        inBlob.pbData = const_cast<BYTE*>(input.data());

        DATA_BLOB entropyBlob{};
        entropyBlob.cbData = static_cast<DWORD>(sizeof(kEntropyText) - 1);
        entropyBlob.pbData = reinterpret_cast<BYTE*>(const_cast<char*>(kEntropyText));

        return CryptUnprotectData(&inBlob, nullptr, &entropyBlob, nullptr, nullptr,
                                  CRYPTPROTECT_UI_FORBIDDEN, &output) != FALSE;
    }

    // Payload layout written by Btwu.Core.CredentialStore: user \n domain \n password \n sid
    bool LoadStoredCredential(StoredCredential& credential)
    {
        const HANDLE file = CreateFileW(Btwu::CredentialFilePath().c_str(), GENERIC_READ,
                                        FILE_SHARE_READ, nullptr, OPEN_EXISTING, FILE_ATTRIBUTE_NORMAL, nullptr);
        if (file == INVALID_HANDLE_VALUE) return false;

        LARGE_INTEGER size{};
        if (!GetFileSizeEx(file, &size) || size.QuadPart <= 0 || size.QuadPart > 64 * 1024)
        {
            CloseHandle(file);
            return false;
        }

        std::vector<BYTE> blob(static_cast<size_t>(size.QuadPart));
        DWORD read = 0;
        const BOOL ok = ReadFile(file, blob.data(), static_cast<DWORD>(blob.size()), &read, nullptr);
        CloseHandle(file);
        if (!ok || read != blob.size()) return false;

        Plaintext plain;
        if (!DpapiUnprotect(blob, plain.Data) || !plain.Data.cbData) return false;
        const char* cursor = reinterpret_cast<const char*>(plain.Data.pbData);
        const char* end = cursor + plain.Data.cbData;
        // Decode straight into the destination. Never make substring copies of the password.
        for (auto field : { &credential.User, &credential.Domain, &credential.Password, &credential.Sid })
        {
            const char* start = cursor;
            while (cursor < end && *cursor != '\n' && *cursor != '\0') ++cursor;
            const int bytes = static_cast<int>(cursor - start);
            if (bytes)
            {
                field->resize(bytes);
                int chars = MultiByteToWideChar(CP_UTF8, MB_ERR_INVALID_CHARS, start, bytes, &(*field)[0], bytes);
                if (chars <= 0) return false;
                field->resize(chars);
            }
            if (field == &credential.Sid)
            {
                if (cursor != end) return false;
            }
            else if (cursor == end || *cursor++ != '\n') return false;
        }
        if (credential.User.empty() || credential.Password.empty()) return false;

        // A local account is addressed as MACHINE\user; the CLI stores "." for "local".
        if (credential.Domain.empty() || credential.Domain == L".")
        {
            wchar_t computer[MAX_COMPUTERNAME_LENGTH + 1]{};
            DWORD length = MAX_COMPUTERNAME_LENGTH + 1;
            credential.Domain = GetComputerNameW(computer, &length) ? computer : L".";
        }
        return true;
    }

    // Is this SID an account SID - something LogonUI can attach a credential to?
    //
    // Account SIDs carry a domain/authority and a relative id:
    //   S-1-5-21-<authority>-<sub1>-<sub2>-<rid>   a local or Active Directory account
    //   S-1-12-1-<...>                             an Entra ID (Azure AD) account
    // Anything else that can appear in this field is an *identity* rather than an account - notably
    // S-1-11-96-..., which is what a Microsoft account's sign-in address resolves to. LogonUI cannot
    // place a credential under such a SID, and in the merged scenario that alone is enough to leave
    // the lock screen with no usable UI: no user tile, no password box, no PIN. Measured on
    // 2026-10-14, and it is the reason this check exists.
    bool LocalAccountSid(const std::wstring& sid)
    {
        return sid.rfind(L"S-1-5-21-", 0) == 0 || sid.rfind(L"S-1-12-1-", 0) == 0;
    }

    // ---------------------------------------------------------------------- logon serialization

    // Resolves the authentication package id for the logon blob. The id and the success flag are
    // reported separately because an id of 0 is legal - "Negotiate" reports 0 on a normal machine -
    // so a zero must not be mistaken for failure.
    bool AuthenticationPackageId(ULONG& packageId)
    {
        static bool lookedUp = false;
        static ULONG cached = 0;
        if (lookedUp)
        {
            packageId = cached;
            return true;
        }

        HANDLE lsa = nullptr;
        const NTSTATUS connectStatus = LsaConnectUntrusted(&lsa);
        if (connectStatus != 0 || lsa == nullptr)
        {
            LogLine(L"LsaConnectUntrusted failed 0x%08X", static_cast<unsigned>(connectStatus));
            return false;
        }

        LSA_STRING packageName{};
        packageName.Length = static_cast<USHORT>(strlen("Negotiate"));
        packageName.MaximumLength = packageName.Length + 1;
        packageName.Buffer = const_cast<char*>("Negotiate");

        ULONG id = 0;
        const NTSTATUS lookupStatus = LsaLookupAuthenticationPackage(lsa, &packageName, &id);
        LsaDeregisterLogonProcess(lsa);
        if (lookupStatus != 0)
        {
            LogLine(L"LsaLookupAuthenticationPackage(Negotiate) failed 0x%08X", static_cast<unsigned>(lookupStatus));
            return false;
        }

        cached = id;
        lookedUp = true;
        LogLine(L"authentication package id = %u", id);
        packageId = id;
        return true;
    }

    // Builds the "packed" KERB_INTERACTIVE_UNLOCK_LOGON that Winlogon and LSA consume.
    //
    // THIS IS THE SUBTLE PART. In the packed form each UNICODE_STRING.Buffer is a byte OFFSET from
    // the start of the blob, not an address, and MaximumLength equals Length (no terminator). LSA
    // receives a copy of the buffer, so a real address would dangle there and the credential would
    // be rejected as malformed. Microsoft's credential provider sample spells this out in
    // KerbInteractiveUnlockLogonPack, and production providers follow the same convention.
    //
    // The blob is handed to LogonUI, which frees rgbSerialization with CoTaskMemFree, so it is
    // allocated with CoTaskMemAlloc rather than owned by a std::vector.
    bool BuildUnlockSerialization(const StoredCredential& credential, KERB_LOGON_SUBMIT_TYPE messageType,
                                  BYTE** rgbSerialization, ULONG* cbSerialization)
    {
        const size_t domainBytes = credential.Domain.size() * sizeof(wchar_t);
        const size_t userBytes = credential.User.size() * sizeof(wchar_t);
        const size_t passwordBytes = credential.Password.size() * sizeof(wchar_t);
        const size_t headerBytes = sizeof(KERB_INTERACTIVE_UNLOCK_LOGON);
        const size_t totalBytes = headerBytes + domainBytes + userBytes + passwordBytes;
        if (totalBytes > 64 * 1024) return false;

        auto* buffer = static_cast<BYTE*>(CoTaskMemAlloc(totalBytes));
        if (buffer == nullptr) return false;
        ZeroMemory(buffer, totalBytes);

        auto* logon = reinterpret_cast<KERB_INTERACTIVE_UNLOCK_LOGON*>(buffer);
        logon->Logon.MessageType = messageType;
        // Left zero on purpose: Winlogon fills in the logon session being unlocked.
        logon->LogonId.LowPart = 0;
        logon->LogonId.HighPart = 0;

        size_t cursor = headerBytes;
        auto pack = [buffer, &cursor](UNICODE_STRING& target, const std::wstring& value)
        {
            const size_t bytes = value.size() * sizeof(wchar_t);
            target.Length = static_cast<USHORT>(bytes);
            target.MaximumLength = static_cast<USHORT>(bytes);
            target.Buffer = reinterpret_cast<PWSTR>(static_cast<ULONG_PTR>(cursor));
            if (bytes > 0) memcpy(buffer + cursor, value.c_str(), bytes);
            cursor += bytes;
        };

        pack(logon->Logon.LogonDomainName, credential.Domain);
        pack(logon->Logon.UserName, credential.User);
        pack(logon->Logon.Password, credential.Password);

        *rgbSerialization = buffer;
        *cbSerialization = static_cast<ULONG>(totalBytes);
        return true;
    }

    // The single place that decides which KERB_LOGON_SUBMIT_TYPE goes into the blob. Kept as one
    // function on purpose: the packed bytes and the log line that describes them must never be able
    // to disagree, and on 2026-10-14 a second, stale copy of this rule made the log announce a
    // "workstation-unlock blob" while the bytes said otherwise.
    //
    //   CPUS_UNLOCK_WORKSTATION (2) -> KerbWorkstationUnlockLogon (7)
    //   CPUS_LOGON              (1) -> KerbInteractiveLogon        (2)
    //
    // Windows 10/11 report the LOCK SCREEN as CPUS_LOGON (the platform merged the two scenarios), and
    // the merge changes which scenario NUMBER arrives, not what LSA expects inside the blob. See the
    // long note in MayOfferCredential for why KerbWorkstationUnlockLogon is wrong for the lock screen.
    KERB_LOGON_SUBMIT_TYPE MessageTypeForScenario(CREDENTIAL_PROVIDER_USAGE_SCENARIO scenario)
    {
        return scenario == CPUS_UNLOCK_WORKSTATION ? KerbWorkstationUnlockLogon : KerbInteractiveLogon;
    }

    // Names the two codes LogonUI reports back. The PAIR is what makes a failed unlock diagnosable,
    // and reading it wrong costs hours: 0xC000006D / 0xC00000E5 is NOT "wrong password" - it is LSA
    // saying the submission could not be carried out at all (on 2026-10-14: a workstation-unlock
    // message type submitted for the merged CPUS_LOGON lock screen, whose zero LogonId names no
    // session). See the message-type note in MayOfferCredential. Written with explicit unsigned
    // casts so the NTSTATUS values do not trip signed/unsigned warnings.
    const wchar_t* LogonFailureHint(NTSTATUS status, NTSTATUS substatus)
    {
        const unsigned code = static_cast<unsigned>(status);
        const unsigned sub = static_cast<unsigned>(substatus);

        if (code == 0xC000006Du && sub == 0xC00000E5u)
            return L"[STATUS_LOGON_FAILURE / STATUS_INTERNAL_ERROR - NOT a wrong password: LSA could "
                   L"not carry the submission out at all. Check the message type against the scenario.]";
        if (sub == 0xC000006Au)
            return L"[STATUS_WRONG_PASSWORD - the stored password really is wrong]";
        if (sub == 0xC0000064u)
            return L"[STATUS_NO_SUCH_USER - that account does not exist on this machine]";
        if (sub == 0xC000006Eu)
            return L"[STATUS_ACCOUNT_RESTRICTION - account policy refused this logon]";
        if (sub == 0xC0000072u)
            return L"[STATUS_ACCOUNT_DISABLED - the account is disabled]";
        if (sub == 0xC0000062u)
            return L"[STATUS_ACCOUNT_LOCKED_OUT - too many failed attempts]";
        return L"";
    }

    // Republished as the suppression deadline; the running agent turns it into SuppressUntilTicks.
    void SuppressAfterFailure()
    {
        const long long until = Btwu::NowDotNetTicks() +
            static_cast<long long>(kFailureSuppressionSeconds) * Btwu::kTicksPerSecond;

        const HANDLE file = CreateFileW(Btwu::PauseFilePath().c_str(), GENERIC_WRITE,
                                        FILE_SHARE_READ | FILE_SHARE_WRITE, nullptr,
                                        CREATE_ALWAYS, FILE_ATTRIBUTE_NORMAL, nullptr);
        if (file == INVALID_HANDLE_VALUE) return;

        char buffer[32]{};
        const int length = sprintf_s(buffer, "%lld", until);
        DWORD written = 0;
        WriteFile(file, buffer, static_cast<DWORD>(length), &written, nullptr);
        CloseHandle(file);
    }

    // "S-1-5-21-..." style comparison that does not care about case or a stray space.
    bool EqualSidText(const std::wstring& left, const std::wstring& right)
    {
        return _wcsicmp(left.c_str(), right.c_str()) == 0;
    }

    // ------------------------------------------------------------------ the offer gate, in one place

    // One owner, transferred from provider to tile and finally to LogonUI.
    struct PreparedUnlock
    {
        ULONG PackageId = 0;
        BYTE* Blob = nullptr;
        ULONG Size = 0;
        std::wstring Sid;
        long long Since = 0;
        ULONGLONG KeyDeadline = 0;
        bool OneClick = false;

        PreparedUnlock() = default;
        PreparedUnlock(const PreparedUnlock&) = delete;
        PreparedUnlock& operator=(const PreparedUnlock&) = delete;
        ~PreparedUnlock()
        {
            if (Blob)
            {
                SecureZeroMemory(Blob, Size);
                CoTaskMemFree(Blob);
            }
        }

        bool Current() const
        {
            const auto p = Btwu::ReadPresence();
            return Blob && p.SinceTicks == Since && p.OneClick == OneClick &&
                   Btwu::ShouldUnlock(p) && !Btwu::IsDisabled() &&
                   (!OneClick || Btwu::OneClickMatches(Sid));
        }
    };

    bool MayOfferCredential(CREDENTIAL_PROVIDER_USAGE_SCENARIO scenario, PreparedUnlock& prepared,
                            std::wstring& why)
    {
        why.clear();
        if (scenario != CPUS_UNLOCK_WORKSTATION && scenario != CPUS_LOGON) return false;
        StoredCredential credential;

        // (1) Is the trigger device here, and is the agent's claim still fresh? A stale heartbeat means
        //     the agent is gone or hung, and "the keyboard is present" can no longer be trusted.
        const Btwu::Presence presence = Btwu::ReadPresence();
        const bool unlock = Btwu::ShouldUnlock(presence);
        if (!unlock)
        {
            why = L"the unlock decision is false (device away, stale heartbeat, paused, or suppressed)";
            return false;
        }

        // (2) Kill switch, read from disk by the DLL itself. Not routed through the agent on purpose:
        //     the moment the lock screen misbehaves, stopping the agent is the first thing anyone does,
        //     and the switch has to keep working after that.
        if (Btwu::IsDisabled())
        {
            why = L"disable.cp is present";
            return false;
        }

        // (3) Can the identity in cred.bin be attached to the user at THIS lock screen? See
        //     Btwu::SessionUserSid. This is the check that exists because of 2026-10-14.
        if (!LoadStoredCredential(credential))
        {
            why = L"cannot load or decrypt cred.bin";
            return false;
        }
        if (!LocalAccountSid(credential.Sid))
        {
            why = L"cred.bin carries no valid account SID - re-run 'KineWinUnlock enroll'";
            return false;
        }

        std::wstring sessionSid;
        if (!Btwu::SessionUserSid(sessionSid))
        {
            why = L"cannot resolve the SID of the user at this lock screen - refusing rather than guess";
            return false;
        }
        if (!EqualSidText(credential.Sid, sessionSid))
        {
            why = L"cred.bin holds " + credential.Sid + L" but this session is " + sessionSid +
                  L" - re-run 'KineWinUnlock enroll' while signed in as that user";
            return false;
        }
        if (presence.OneClick && !Btwu::OneClickMatches(sessionSid))
        {
            why = L"one-click mode requires the opted-in console session";
            return false;
        }
        prepared.OneClick = presence.OneClick;
        prepared.Sid = credential.Sid;

        // (4) Resolve the authentication package and pack the blob now, so that the promise made by
        //     GetCredentialCount is one this provider can actually keep.
        if (!AuthenticationPackageId(prepared.PackageId))
        {
            why = L"no Negotiate authentication package";
            return false;
        }

        // Windows 10/11 also use CPUS_LOGON at a lock screen. The packed message
        // type must still follow the supplied scenario.
        prepared.Since = presence.SinceTicks;
        if (!BuildUnlockSerialization(credential, MessageTypeForScenario(scenario),
                                      &prepared.Blob, &prepared.Size))
        {
            why = L"cannot build the unlock serialization";
            return false;
        }
        return true;
    }

    // ---------------------------------------------------------------------------- presence watch

    // The agent rewrites presence.dat on a keepalive (and immediately on every real transition), so
    // watching the directory for that write is both faster and far cheaper than re-reading and
    // re-parsing the file on a one-second timer. The timer is kept only as a backstop for a missed
    // notification; the steady state is one wakeup per change.
    const DWORD kPresenceRecheckMs = 5000;

    // LogonUI does not re-poll credential providers on its own. Without this, walking back to the
    // machine with the lock screen already up would leave the unlock tile hidden until the user
    // touches something - which defeats the whole point.
    class PresenceWatcher
    {
    public:
        static PresenceWatcher& Instance()
        {
            static PresenceWatcher watcher;
            return watcher;
        }

        void Advise(ICredentialProviderEvents* events, UINT_PTR context)
        {
            EnterCriticalSection(&m_lock);
            if (m_stream != nullptr)
            {
                m_stream->Release();
                m_stream = nullptr;
            }
            if (events != nullptr)
                CoMarshalInterThreadInterfaceInStream(IID_ICredentialProviderEvents, events, &m_stream);
            m_dropEvents = false;
            m_context = context;
            m_adoptStream = true;
            LeaveCriticalSection(&m_lock);

            EnsureThread();
            Wake();
        }

        void Unadvise()
        {
            EnterCriticalSection(&m_lock);
            m_dropEvents = true;
            LeaveCriticalSection(&m_lock);
            Wake();
        }

    private:
        PresenceWatcher()
        {
            InitializeCriticalSection(&m_lock);
            m_wake = CreateEventW(nullptr, FALSE, FALSE, nullptr);
            m_lastConnection = ActiveConnection();
        }

        static long long ActiveConnection()
        {
            const auto p = Btwu::ReadPresence();
            return Btwu::ShouldUnlock(p) && !Btwu::IsDisabled() ? p.SinceTicks : 0;
        }

        ~PresenceWatcher()
        {
            if (m_thread != nullptr) CloseHandle(m_thread);
            if (m_wake != nullptr) CloseHandle(m_wake);
            DeleteCriticalSection(&m_lock);
        }

        void EnsureThread()
        {
            EnterCriticalSection(&m_lock);
            if (m_thread == nullptr)
            {
                m_thread = CreateThread(nullptr, 0, &PresenceWatcher::ThreadProc, this, 0, nullptr);
                if (m_thread != nullptr)
                    InterlockedIncrement(&g_watcherThreads);
            }
            LeaveCriticalSection(&m_lock);
        }

        void Wake()
        {
            if (m_wake != nullptr) SetEvent(m_wake);
        }

        static DWORD WINAPI ThreadProc(LPVOID parameter)
        {
            auto* self = static_cast<PresenceWatcher*>(parameter);
            CoInitializeEx(nullptr, COINIT_APARTMENTTHREADED);

            ICredentialProviderEvents* events = nullptr;
            UINT_PTR context = 0;

            // Fails when the data directory does not exist yet; the timeout-only wait below is then
            // exactly the old behaviour, so this degrades to "slower" rather than "broken".
            HANDLE change = FindFirstChangeNotificationW(
                Btwu::DataDirectory().c_str(), FALSE,
                FILE_NOTIFY_CHANGE_LAST_WRITE | FILE_NOTIFY_CHANGE_FILE_NAME);

            // An exception that escapes a thread procedure calls std::terminate, which would kill
            // LogonUI - the one outcome this DLL must never cause. Everything below is wrapped, and the
            // loop keeps going so a single bad iteration cannot silently stop presence updates either.
            try
            {
                for (;;)
                {
                    bool adopt = false, drop = false;
                    IStream* stream = nullptr;

                    EnterCriticalSection(&self->m_lock);
                    if (self->m_adoptStream)
                    {
                        self->m_adoptStream = false;
                        adopt = true;
                        stream = self->m_stream;
                        self->m_stream = nullptr;
                        context = self->m_context;
                    }
                    if (self->m_dropEvents)
                    {
                        self->m_dropEvents = false;
                        drop = true;
                    }
                    LeaveCriticalSection(&self->m_lock);

                    if (adopt)
                    {
                        if (events != nullptr) { events->Release(); events = nullptr; }
                        if (stream != nullptr &&
                            FAILED(CoGetInterfaceAndReleaseStream(stream, IID_ICredentialProviderEvents,
                                                                  reinterpret_cast<void**>(&events))))
                            events = nullptr;
                        LogLine(L"notifier attached (%s)", events != nullptr ? L"ok" : L"failed");
                    }
                    if (drop && events != nullptr)
                    {
                        events->Release();
                        events = nullptr;
                    }

                    if (!events)
                    {
                        WaitForSingleObject(self->m_wake, INFINITE);
                        continue;
                    }
                    // A fast disconnect/reconnect may collapse into one directory notification.
                    // Refresh on connection identity as well as on presence/absence.
                    const auto connection = ActiveConnection();
                    if (connection != self->m_lastConnection && SUCCEEDED(events->CredentialsChanged(context)))
                        self->m_lastConnection = connection;

                    if (change != INVALID_HANDLE_VALUE)
                    {
                        const HANDLE handles[2] = { self->m_wake, change };
                        const DWORD signalled = WaitForMultipleObjects(2, handles, FALSE, kPresenceRecheckMs);
                        if (signalled == WAIT_OBJECT_0 + 1)
                        {
                            if (!FindNextChangeNotification(change))
                            {
                                FindCloseChangeNotification(change);
                                change = INVALID_HANDLE_VALUE;
                            }
                        }
                    }
                    else
                    {
                        WaitForSingleObject(self->m_wake, kPresenceRecheckMs);
                    }
                }
            }
            catch (const std::exception& error)
            {
                LogLine(L"watcher thread: %S", error.what());
            }
            catch (...)
            {
                LogLine(L"watcher thread: unknown exception");
            }

            if (change != INVALID_HANDLE_VALUE) FindCloseChangeNotification(change);
            if (events != nullptr) events->Release();
            CoUninitialize();
            return 0;
        }

        CRITICAL_SECTION m_lock{};
        HANDLE m_thread = nullptr;
        HANDLE m_wake = nullptr;
        IStream* m_stream = nullptr;
        UINT_PTR m_context = 0;
        bool m_adoptStream = false;
        bool m_dropEvents = false;
        long long m_lastConnection = 0;
    };

    // ------------------------------------------------------------------------------- field layout

    enum FIELD_ID { FI_LOGO, FI_PROVIDER_LABEL, FI_ENTRY, FI_SUBMIT, FI_COUNT };

    constexpr wchar_t kReady[] = L"Kine_Unlocked";
    constexpr wchar_t kLocked[] = L"Kine_Locked";
    const CREDENTIAL_PROVIDER_FIELD_DESCRIPTOR g_fieldDescriptors[FI_COUNT] =
    {
        { FI_LOGO, CPFT_TILE_IMAGE, const_cast<PWSTR>(kReady), CPFG_CREDENTIAL_PROVIDER_LOGO },
        { FI_PROVIDER_LABEL, CPFT_SMALL_TEXT, const_cast<PWSTR>(kReady), CPFG_CREDENTIAL_PROVIDER_LABEL },
        { FI_ENTRY, CPFT_EDIT_TEXT, const_cast<PWSTR>(kReady), GUID_NULL },
        { FI_SUBMIT, CPFT_SUBMIT_BUTTON, const_cast<PWSTR>(L""), GUID_NULL },
    };

    // CredentialsChanged can retire the originating tile before GetCredentialCount.
    // Keep only the connection epoch and a short deadline on the provider apartment.
    struct KeyRequest
    {
        ICredentialProviderEvents* Events;
        UINT_PTR Context;
        ULONGLONG Deadline = 0;
        long long Since = 0;

        KeyRequest(ICredentialProviderEvents* events, UINT_PTR context) : Events(events), Context(context)
        {
            Events->AddRef();
        }
        ~KeyRequest() { Events->Release(); }

        void Cancel() { Deadline = 0; }

        bool Pending(long long since) const
        {
            return Deadline && Since == since && GetTickCount64() <= Deadline;
        }

        void Request(long long since)
        {
            if (Pending(since)) return;
            Since = since;
            Deadline = GetTickCount64() + 1500;
            if (FAILED(Events->CredentialsChanged(Context))) Cancel();
        }
    };

    class CBtwuCredential : public ICredentialProviderCredential2
    {
    public:
        CBtwuCredential(std::unique_ptr<PreparedUnlock> prepared, const std::shared_ptr<KeyRequest>& keys)
            : m_prepared(std::move(prepared)), m_keys(keys)
        {
            InterlockedIncrement(&g_referenceCount);
        }

        // IUnknown
        IFACEMETHODIMP QueryInterface(REFIID riid, void** ppv) override
        {
            if (ppv == nullptr) return E_POINTER;
            *ppv = nullptr;

            if (IsEqualIID(riid, IID_IUnknown) || IsEqualIID(riid, IID_ICredentialProviderCredential))
                *ppv = static_cast<ICredentialProviderCredential*>(this);
            else if (IsEqualIID(riid, IID_ICredentialProviderCredential2))
                *ppv = static_cast<ICredentialProviderCredential2*>(this);
            else
                return E_NOINTERFACE;

            AddRef();
            return S_OK;
        }

        IFACEMETHODIMP_(ULONG) AddRef() override { return InterlockedIncrement(&m_references); }

        IFACEMETHODIMP_(ULONG) Release() override
        {
            const ULONG count = InterlockedDecrement(&m_references);
            if (count == 0) delete this;
            return count;
        }

        // ICredentialProviderCredential
        IFACEMETHODIMP Advise(ICredentialProviderCredentialEvents*) override { return S_OK; }

        IFACEMETHODIMP UnAdvise() override { return SetDeselected(); }

        IFACEMETHODIMP SetSelected(BOOL* autoLogon) override
        {
            if (!autoLogon) return E_POINTER;
            *autoLogon = FALSE;
            BTWU_COM_GUARD({
                m_selected = true;
                const bool requested = m_prepared->KeyDeadline &&
                                       GetTickCount64() <= m_prepared->KeyDeadline;
                if ((requested || (!m_prepared->OneClick && Btwu::AutoSubmitUnlock())) && m_prepared->Current())
                    *autoLogon = TRUE;
                return S_OK;
            })
        }

        IFACEMETHODIMP SetDeselected() override
        {
            m_selected = false;
            // Do not revoke a request already handed to the provider for re-enumeration.
            m_prepared->KeyDeadline = 0;
            return S_OK;
        }

        IFACEMETHODIMP GetFieldState(DWORD fieldId, CREDENTIAL_PROVIDER_FIELD_STATE* pcpfs,
                                     CREDENTIAL_PROVIDER_FIELD_INTERACTIVE_STATE* pcpfis) override
        {
            if (pcpfs == nullptr || pcpfis == nullptr) return E_POINTER;
            *pcpfis = CPFIS_NONE;

            switch (fieldId)
            {
            case FI_PROVIDER_LABEL: *pcpfs = CPFS_HIDDEN; return S_OK;
            case FI_LOGO: *pcpfs = CPFS_DISPLAY_IN_BOTH; return S_OK;
            case FI_SUBMIT: *pcpfs = CPFS_DISPLAY_IN_SELECTED_TILE; return S_OK;
            case FI_ENTRY:
                // The point of this field: it is the only thing in the tile that can take keyboard
                // focus, and a focused edit field is what makes Enter reach the submit button.
                *pcpfs = CPFS_DISPLAY_IN_SELECTED_TILE;
                *pcpfis = CPFIS_FOCUSED;
                return S_OK;
            default:                                                return E_INVALIDARG;
            }
        }

        IFACEMETHODIMP GetStringValue(DWORD fieldId, PWSTR* ppwsz) override
        {
            if (ppwsz == nullptr) return E_POINTER;
            switch (fieldId)
            {
            case FI_PROVIDER_LABEL:
                BTWU_COM_GUARD({
                    return SHStrDupW(m_prepared->Current() ? kReady : kLocked, ppwsz);
                })
            case FI_ENTRY:
            case FI_SUBMIT: return SHStrDupW(L"", ppwsz);
            default: return E_INVALIDARG;
            }
        }

        IFACEMETHODIMP GetBitmapValue(DWORD fieldId, HBITMAP* phbmp) override
        {
            if (!phbmp) return E_POINTER;
            *phbmp = nullptr;
            if (fieldId != FI_LOGO) return E_INVALIDARG;
            *phbmp = Btwu::TileLogo();
            return *phbmp ? S_OK : E_OUTOFMEMORY;
        }

        IFACEMETHODIMP GetCheckboxValue(DWORD, BOOL* pbChecked, PWSTR* ppwszLabel) override
        {
            if (pbChecked != nullptr) *pbChecked = FALSE;
            if (ppwszLabel != nullptr) *ppwszLabel = nullptr;
            return E_NOTIMPL;
        }

        IFACEMETHODIMP GetSubmitButtonValue(DWORD fieldId, DWORD* pdwAdjacentTo) override
        {
            if (pdwAdjacentTo == nullptr) return E_POINTER;
            if (fieldId != FI_SUBMIT) return E_INVALIDARG;
            // Attach the button to the edit field, not to the status line: this is where the arrow is
            // drawn, and it is the field the button is associated with for keyboard purposes.
            *pdwAdjacentTo = FI_ENTRY;
            return S_OK;
        }

        IFACEMETHODIMP GetComboBoxValueCount(DWORD, DWORD* pcItems, DWORD*) override
        {
            if (pcItems != nullptr) *pcItems = 0;
            return E_NOTIMPL;
        }

        IFACEMETHODIMP GetComboBoxValueAt(DWORD, DWORD, PWSTR*) override { return E_NOTIMPL; }

        IFACEMETHODIMP SetStringValue(DWORD fieldId, PCWSTR value) override
        {
            if (fieldId != FI_ENTRY) return E_INVALIDARG;
            // LogonUI owns keyboard focus. Never store, log or simulate keystrokes.
            if (!m_selected || !value || !*value) return S_OK;
            BTWU_COM_GUARD({
                auto keys = m_keys.lock();
                if (m_prepared->KeyDeadline && GetTickCount64() > m_prepared->KeyDeadline)
                    m_prepared->KeyDeadline = 0;
                if (keys && !m_prepared->KeyDeadline && m_prepared->Current())
                    keys->Request(m_prepared->Since);
                return S_OK;
            })
        }

        IFACEMETHODIMP SetCheckboxValue(DWORD, BOOL) override { return E_NOTIMPL; }
        IFACEMETHODIMP SetComboBoxSelectedValue(DWORD, DWORD) override { return E_NOTIMPL; }
        IFACEMETHODIMP CommandLinkClicked(DWORD) override { return E_NOTIMPL; }

        IFACEMETHODIMP GetSerialization(CREDENTIAL_PROVIDER_GET_SERIALIZATION_RESPONSE* pcpgsr,
                                        CREDENTIAL_PROVIDER_CREDENTIAL_SERIALIZATION* pcpcs,
                                        PWSTR* ppwszOptionalStatusText,
                                        CREDENTIAL_PROVIDER_STATUS_ICON* pcpsiOptionalStatusIcon) override
        {
            if (pcpgsr == nullptr || pcpcs == nullptr) return E_POINTER;
            if (ppwszOptionalStatusText != nullptr) *ppwszOptionalStatusText = nullptr;
            if (pcpsiOptionalStatusIcon != nullptr) *pcpsiOptionalStatusIcon = CPSI_NONE;

            *pcpgsr = CPGSR_NO_CREDENTIAL_NOT_FINISHED;
            ZeroMemory(pcpcs, sizeof(*pcpcs));
            BTWU_COM_GUARD({
                if (auto keys = m_keys.lock()) keys->Cancel();
                if (m_prepared->KeyDeadline && GetTickCount64() > m_prepared->KeyDeadline)
                {
                    m_prepared->KeyDeadline = 0;
                    return S_OK;
                }
                std::wstring sid;
                if (!Btwu::SessionUserSid(sid) || !EqualSidText(sid, m_prepared->Sid) ||
                    !m_prepared->Current()) return S_OK;

                LogLine(L"GetSerialization: submitted (%s)",
                        m_prepared->KeyDeadline ? L"key confirmation" : L"standard");
                pcpcs->ulAuthenticationPackage = m_prepared->PackageId;
                pcpcs->clsidCredentialProvider = CLSID_BtwuCredProv;
                pcpcs->rgbSerialization = std::exchange(m_prepared->Blob, nullptr);
                pcpcs->cbSerialization = m_prepared->Size;
                *pcpgsr = CPGSR_RETURN_CREDENTIAL_FINISHED;
                return S_OK;
            })
        }

        IFACEMETHODIMP ReportResult(NTSTATUS status, NTSTATUS substatus, PWSTR* ppwszOptionalStatusText,
                                    CREDENTIAL_PROVIDER_STATUS_ICON* pcpsiOptionalStatusIcon) override
        {
            if (ppwszOptionalStatusText != nullptr) *ppwszOptionalStatusText = nullptr;
            if (pcpsiOptionalStatusIcon != nullptr) *pcpsiOptionalStatusIcon = CPSI_NONE;

            if (status == 0 /* STATUS_SUCCESS */)
            {
                LogLine(L"ReportResult: unlock succeeded");
                // The keyboard was present an instant ago - it just unlocked this machine. Tell the
                // agent to stop treating its idle disconnect as "the user walked away", so the screen
                // is not locked again a minute later. See Btwu::kUnlockCooldownSeconds.
                Btwu::WriteUnlockCooldown();
                LogLine(L"  post-unlock dwell published: no absence lock for %llds",
                        Btwu::kUnlockCooldownSeconds);
            }
            else
            {
                LogLine(L"ReportResult: logon failed (0x%08X / 0x%08X) %s, suppressing auto-unlock for %llds",
                        static_cast<unsigned>(status), static_cast<unsigned>(substatus),
                        LogonFailureHint(status, substatus), kFailureSuppressionSeconds);
                SuppressAfterFailure();
            }
            return S_OK;
        }

        // ICredentialProviderCredential2
        IFACEMETHODIMP GetUserSid(PWSTR* ppszSid) override
        {
            if (ppszSid == nullptr) return E_POINTER;
            *ppszSid = nullptr;

            return SHStrDupW(m_prepared->Sid.c_str(), ppszSid);
        }

    private:
        ~CBtwuCredential()
        {
            InterlockedDecrement(&g_referenceCount);
        }

        long m_references = 1;
        bool m_selected = false;
        std::unique_ptr<PreparedUnlock> m_prepared;
        std::weak_ptr<KeyRequest> m_keys;
    };

    // -------------------------------------------------------------------------------- provider

    class CBtwuProvider : public ICredentialProvider
    {
    public:
        CBtwuProvider() { InterlockedIncrement(&g_referenceCount); }

        IFACEMETHODIMP QueryInterface(REFIID riid, void** ppv) override
        {
            if (ppv == nullptr) return E_POINTER;
            if (IsEqualIID(riid, IID_IUnknown) || IsEqualIID(riid, IID_ICredentialProvider))
            {
                *ppv = static_cast<ICredentialProvider*>(this);
                AddRef();
                return S_OK;
            }
            *ppv = nullptr;
            return E_NOINTERFACE;
        }

        IFACEMETHODIMP_(ULONG) AddRef() override { return InterlockedIncrement(&m_references); }

        IFACEMETHODIMP_(ULONG) Release() override
        {
            const ULONG count = InterlockedDecrement(&m_references);
            if (count == 0) delete this;
            return count;
        }

        IFACEMETHODIMP SetUsageScenario(CREDENTIAL_PROVIDER_USAGE_SCENARIO scenario, DWORD) override
        {
            // Wrapped like GetSerialization even though nothing here allocates on the happy path:
            // LogLine builds a std::string, and this DLL runs inside LogonUI, where an exception
            // crossing a COM boundary hands the sign-in UI garbage. Failing this call is harmless -
            // LogonUI just ignores the provider and the built-in tiles behave exactly as before.
            BTWU_COM_GUARD({
                m_scenario = CPUS_INVALID;
                m_prepared.reset();
                if (m_keys) m_keys->Cancel();
                LogLine(L"SetUsageScenario(%u) in pid %lu", static_cast<unsigned>(scenario),
                        GetCurrentProcessId());

                // The kill switch, checked before anything else so that dropping disable.cp makes this
                // provider vanish from every scenario without needing an uninstall. It is the escape
                // hatch for a lock screen this provider has broken: the user has a shell (via another
                // account, safe mode, or by unlocking with Windows Hello) and can create the file.
                if (Btwu::IsDisabled())
                {
                    LogLine(L"  refused: %s is present - provider disabled by operator",
                            Btwu::DisableFilePath().c_str());
                    return E_NOTIMPL;
                }

                // Unlock only, on purpose. See the block comment at the top of this file for why
                // CPUS_LOGON counts as an unlock on Windows 10/11, and why it needs a second check.
                switch (scenario)
                {
                case CPUS_UNLOCK_WORKSTATION:
                    // The classic lock screen. Unambiguous, and what an older Windows asks for.
                    LogLine(L"  accepted: CPUS_UNLOCK_WORKSTATION");
                    break;

                case CPUS_LOGON:
                {
                    // The merged Windows 10/11 scenario: a lock screen AND a logon screen. Only the
                    // former may auto-unlock, and a signed-in session is the documented way to tell
                    // them apart - see Btwu::QuerySessionUser.
                    wchar_t user[Btwu::kMaxSessionNameChars]{};
                    wchar_t domain[Btwu::kMaxSessionNameChars]{};
                    const bool signedIn = Btwu::QuerySessionUser(user, Btwu::kMaxSessionNameChars,
                                                                 domain, Btwu::kMaxSessionNameChars);
                    LogLine(L"  CPUS_LOGON: session user = '%s\\%s' -> treating as %s", domain, user,
                            signedIn ? L"lock screen (accepted)" : L"logon screen (refused)");
                    if (!signedIn)
                    {
                        // A real logon screen: nobody is signed in, so there is no session to come
                        // back to and auto sign-in must stay impossible. This also covers a fresh
                        // boot, which is deliberately not supported.
                        return E_NOTIMPL;
                    }
                    break;
                }

                default:
                    // CPUS_CREDUI is the important one: accepting it would let the stored password
                    // silently approve a UAC elevation prompt. CPUS_CHANGE_PASSWORD and CPUS_PLAP
                    // have nothing to do with unlocking.
                    LogLine(L"  refused: scenario %u is not an unlock", static_cast<unsigned>(scenario));
                    return E_NOTIMPL;
                }

                // Recorded only when accepted, so a refused call cannot change the message type the
                // credential will later build.
                m_scenario = scenario;
                return S_OK;
            })
        }

        IFACEMETHODIMP SetSerialization(const CREDENTIAL_PROVIDER_CREDENTIAL_SERIALIZATION*) override
        {
            return S_OK;
        }

        IFACEMETHODIMP Advise(ICredentialProviderEvents* events, UINT_PTR context) override
        {
            BTWU_COM_GUARD({
                m_keys.reset();
                if (events) m_keys = std::make_shared<KeyRequest>(events, context);
                PresenceWatcher::Instance().Advise(events, context);
                return S_OK;
            })
        }

        IFACEMETHODIMP UnAdvise() override
        {
            m_keys.reset();
            m_prepared.reset();
            PresenceWatcher::Instance().Unadvise();
            return S_OK;
        }

        IFACEMETHODIMP GetFieldDescriptorCount(DWORD* pdwCount) override
        {
            if (pdwCount == nullptr) return E_POINTER;
            *pdwCount = FI_COUNT;
            LogLine(L"GetFieldDescriptorCount -> %u", FI_COUNT);
            return S_OK;
        }

        IFACEMETHODIMP GetFieldDescriptorAt(DWORD index, CREDENTIAL_PROVIDER_FIELD_DESCRIPTOR** ppcpfd) override
        {
            if (ppcpfd == nullptr) return E_POINTER;
            *ppcpfd = nullptr;
            if (index >= FI_COUNT) return E_INVALIDARG;

            auto* descriptor = static_cast<CREDENTIAL_PROVIDER_FIELD_DESCRIPTOR*>(
                CoTaskMemAlloc(sizeof(CREDENTIAL_PROVIDER_FIELD_DESCRIPTOR)));
            if (descriptor == nullptr) return E_OUTOFMEMORY;
            ZeroMemory(descriptor, sizeof(*descriptor));

            descriptor->dwFieldID = g_fieldDescriptors[index].dwFieldID;
            descriptor->cpft = g_fieldDescriptors[index].cpft;
            descriptor->guidFieldType = g_fieldDescriptors[index].guidFieldType;
            if (FAILED(SHStrDupW(g_fieldDescriptors[index].pszLabel, &descriptor->pszLabel)))
            {
                CoTaskMemFree(descriptor);
                return E_OUTOFMEMORY;
            }
            *ppcpfd = descriptor;
            return S_OK;
        }

        IFACEMETHODIMP GetCredentialCount(DWORD* pdwCount, DWORD* pdwDefault, BOOL* pbAutoLogonWithDefault) override
        {
            if (pdwCount == nullptr || pdwDefault == nullptr || pbAutoLogonWithDefault == nullptr)
                return E_POINTER;

            *pdwCount = 0;
            *pdwDefault = CREDENTIAL_PROVIDER_NO_DEFAULT;
            *pbAutoLogonWithDefault = FALSE;
            BTWU_COM_GUARD({
                m_prepared.reset();
                auto prepared = std::make_unique<PreparedUnlock>();
                std::wstring why;
                if (!MayOfferCredential(m_scenario, *prepared, why))
                {
                    if (m_keys) m_keys->Cancel();
                    LogLine(L"GetCredentialCount -> count=0: %s", why.c_str());
                    return S_OK;
                }
                if (m_keys)
                {
                    if (m_keys->Pending(prepared->Since))
                    {
                        prepared->KeyDeadline = m_keys->Deadline;
                        LogLine(L"GetCredentialCount: confirmed, requesting submission");
                    }
                    else m_keys->Cancel();
                }
                const bool submit = prepared->KeyDeadline || (!prepared->OneClick && Btwu::AutoSubmitUnlock());
                m_prepared = std::move(prepared);
                *pdwCount = 1;
                *pdwDefault = 0;
                *pbAutoLogonWithDefault = submit ? TRUE : FALSE;
                return S_OK;
            })
        }

        IFACEMETHODIMP GetCredentialAt(DWORD index, ICredentialProviderCredential** ppcpc) override
        {
            if (!ppcpc) return E_POINTER;
            *ppcpc = nullptr;
            if (index != 0) return E_INVALIDARG;

            BTWU_COM_GUARD({
                auto prepared = std::move(m_prepared);
                if (!prepared)
                {
                    prepared = std::make_unique<PreparedUnlock>();
                    std::wstring why;
                    if (!MayOfferCredential(m_scenario, *prepared, why)) return E_INVALIDARG;
                }
                // Counting does not consume a key. Transfer it exactly once to the
                // new credential and honour it in both LogonUI submission paths.
                if (prepared->KeyDeadline)
                {
                    if (!m_keys || !m_keys->Pending(prepared->Since) ||
                        m_keys->Deadline != prepared->KeyDeadline)
                        return E_INVALIDARG;
                    m_keys->Cancel();
                }
                if (!prepared->Current()) return E_INVALIDARG;
                *ppcpc = new (std::nothrow) CBtwuCredential(std::move(prepared), m_keys);
                return *ppcpc ? S_OK : E_OUTOFMEMORY;
            })
        }

    private:
        ~CBtwuProvider() { InterlockedDecrement(&g_referenceCount); }

        long m_references = 1;
        CREDENTIAL_PROVIDER_USAGE_SCENARIO m_scenario = CPUS_INVALID;
        std::unique_ptr<PreparedUnlock> m_prepared;
        std::shared_ptr<KeyRequest> m_keys;
    };

    // --------------------------------------------------------------------------- class factory

    class CBtwuClassFactory : public IClassFactory
    {
    public:
        IFACEMETHODIMP QueryInterface(REFIID riid, void** ppv) override
        {
            if (ppv == nullptr) return E_POINTER;
            if (IsEqualIID(riid, IID_IUnknown) || IsEqualIID(riid, IID_IClassFactory))
            {
                *ppv = static_cast<IClassFactory*>(this);
                AddRef();
                return S_OK;
            }
            *ppv = nullptr;
            return E_NOINTERFACE;
        }

        IFACEMETHODIMP_(ULONG) AddRef() override { return InterlockedIncrement(&m_references); }

        IFACEMETHODIMP_(ULONG) Release() override
        {
            const ULONG count = InterlockedDecrement(&m_references);
            if (count == 0) delete this;
            return count;
        }

        IFACEMETHODIMP CreateInstance(IUnknown* outer, REFIID riid, void** ppv) override
        {
            if (ppv == nullptr) return E_POINTER;
            *ppv = nullptr;
            if (outer != nullptr) return CLASS_E_NOAGGREGATION;

            auto* provider = new (std::nothrow) CBtwuProvider();
            if (provider == nullptr) return E_OUTOFMEMORY;

            const HRESULT hr = provider->QueryInterface(riid, ppv);
            provider->Release();
            return hr;
        }

        IFACEMETHODIMP LockServer(BOOL lock) override
        {
            if (lock) InterlockedIncrement(&g_serverLocks);
            else InterlockedDecrement(&g_serverLocks);
            return S_OK;
        }

    private:
        long m_references = 1;
    };

} // namespace

// ------------------------------------------------------------------------------------ exports

STDAPI DllGetClassObject(REFCLSID rclsid, REFIID riid, void** ppv)
{
    if (ppv == nullptr) return E_POINTER;
    *ppv = nullptr;
    if (!IsEqualCLSID(rclsid, CLSID_BtwuCredProv)) return CLASS_E_CLASSNOTAVAILABLE;

    auto* factory = new (std::nothrow) CBtwuClassFactory();
    if (factory == nullptr) return E_OUTOFMEMORY;

    const HRESULT hr = factory->QueryInterface(riid, ppv);
    factory->Release();
    return hr;
}

STDAPI DllCanUnloadNow()
{
    // The presence watcher owns a thread that outlives every COM object, because LogonUI has to keep
    // being told when the device comes back. Letting COM unload the DLL underneath that thread would
    // unmap the code it is executing - the one failure mode here that could take LogonUI down, and the
    // exact bug that "the reference implementation" gets away with only because it is never unloaded
    // while advised. Keep the image resident for as long as the thread lives.
    if (WatcherThreadAlive()) return S_FALSE;

    return (g_referenceCount == 0 && g_serverLocks == 0) ? S_OK : S_FALSE;
}

BOOL WINAPI DllMain(HINSTANCE instance, DWORD reason, LPVOID)
{
    if (reason == DLL_PROCESS_ATTACH)
    {
        DisableThreadLibraryCalls(instance);
        // No logging here on purpose. DllMain runs under the loader lock, and CreateFileW/WriteFile can
        // load a filter driver or a DLL in turn - a documented deadlock that would freeze LogonUI before
        // any credential provider is even enumerated. The first SetUsageScenario logs the pid instead.
    }
    return TRUE;
}
