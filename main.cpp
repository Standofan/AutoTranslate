// AutoTranslate — переводит набранный текст RU -> EN по F8 и заменяет его в поле.
// Без хуков, инъекций и чтения чужой памяти. Сборка: build_msvc.bat / build_mingw.bat.

#ifndef _WIN32_WINNT
#define _WIN32_WINNT 0x0601 // Windows 7+: нужны GetTickCount64 и WinHTTP
#endif
#ifndef WINVER
#define WINVER 0x0601
#endif

#include <windows.h>
#include <shellapi.h>
#include <winhttp.h>

#include <cstring>
#include <cwchar>
#include <string>
#include <vector>

namespace {

const int kHotkeyTranslate = 1; // F8
const int kHotkeyExit = 2;      // Ctrl+Alt+F12 (запасной выход)

const UINT kDebounceMs = 200; // защита от двойного срабатывания

// Трей: скрытое message-only окно + иконка в системной области уведомлений.
const wchar_t kTrayClassName[] = L"AutoTranslateMsgWnd";
const wchar_t kTrayTooltip[] = L"AutoTranslate (F8 — перевести)";
const wchar_t kTrayExitText[] = L"Выход";
const UINT kTrayCallbackMessage = WM_APP + 1;
const UINT kTrayIconId = 1;
const UINT kTrayExitCommand = 1;

const int kClipboardRetries = 5;
const DWORD kClipboardRetryDelayMs = 20;

// Задержки: играм и Electron нужно время, чтобы обработать нажатие и обновить буфер.
const DWORD kDelayAfterSelectMs = 40;  // после Ctrl+A
const DWORD kDelayAfterCopyMs = 80;    // после Ctrl+C
const DWORD kDelayAfterPasteMs = 80;   // после Ctrl+V
const DWORD kDelayBeforeRestoreMs = 100; // перед восстановлением буфера

const int kHttpTimeoutMs = 5000; // ~5 секунд на каждую фазу WinHTTP
const size_t kMaxResponseBytes = 4u * 1024u * 1024u;

const wchar_t kTranslateHost[] = L"translate.googleapis.com";
const wchar_t kUserAgent[] = L"Mozilla/5.0";
const char kTranslatePathPrefix[] =
    "/translate_a/single?client=gtx&sl=ru&tl=en&dt=t&q=";

// В Windows SDK нет констант VK_A / VK_C / VK_V: виртуальные коды латинских
// букв совпадают с их ASCII-кодами ('A', 'C', 'V').
const BYTE kVkA = static_cast<BYTE>('A');
const BYTE kVkC = static_cast<BYTE>('C');
const BYTE kVkV = static_cast<BYTE>('V');

// Отладочный лог (только при --debug).
class DebugLog {
public:
    void Enable(bool enable) {
        enabled_ = false;
        path_.clear();
        if (!enable) {
            return;
        }

        // %TEMP%\AutoTranslate_debug.log
        std::vector<wchar_t> buffer(MAX_PATH + 1);
        DWORD length = GetTempPathW(static_cast<DWORD>(buffer.size()), buffer.data());
        if (length == 0) {
            return;
        }
        if (length >= buffer.size()) {
            buffer.resize(static_cast<size_t>(length) + 1);
            length = GetTempPathW(static_cast<DWORD>(buffer.size()), buffer.data());
            if (length == 0 || length >= buffer.size()) {
                return;
            }
        }

        path_.assign(buffer.data(), length);
        if (!path_.empty() && path_.back() != L'\\' && path_.back() != L'/') {
            path_.push_back(L'\\');
        }
        path_ += L"AutoTranslate_debug.log";
        enabled_ = true;
    }

    bool enabled() const {
        return enabled_;
    }

    // В лог не попадает текст пользователя.
    void Write(const std::string& message) const {
        if (!enabled_) {
            return;
        }
        const std::string line =
            "[" + std::to_string(static_cast<unsigned long long>(GetTickCount64())) +
            " ms] " + message + "\r\n";

        HANDLE file = CreateFileW(path_.c_str(), FILE_APPEND_DATA,
                                  FILE_SHARE_READ | FILE_SHARE_WRITE, nullptr,
                                  OPEN_ALWAYS, FILE_ATTRIBUTE_NORMAL, nullptr);
        if (file == INVALID_HANDLE_VALUE) {
            return;
        }
        DWORD written = 0;
        WriteFile(file, line.data(), static_cast<DWORD>(line.size()), &written, nullptr);
        CloseHandle(file);
    }

private:
    bool enabled_ = false;
    std::wstring path_;
};

bool HasDebugFlag() {
    int argc = 0;
    LPWSTR* argv = CommandLineToArgvW(GetCommandLineW(), &argc);
    if (argv == nullptr) {
        return false;
    }
    bool found = false;
    for (int i = 1; i < argc; ++i) {
        if (wcscmp(argv[i], L"--debug") == 0) {
            found = true;
            break;
        }
    }
    LocalFree(argv);
    return found;
}

// Преобразование строк UTF-8 <-> UTF-16.
std::wstring Utf8ToWide(const std::string& text) {
    if (text.empty()) {
        return std::wstring();
    }
    const int length = static_cast<int>(text.size());
    const int needed = MultiByteToWideChar(CP_UTF8, 0, text.data(), length, nullptr, 0);
    if (needed <= 0) {
        return std::wstring();
    }
    std::wstring result(static_cast<size_t>(needed), L'\0');
    if (MultiByteToWideChar(CP_UTF8, 0, text.data(), length, &result[0], needed) <= 0) {
        return std::wstring();
    }
    return result;
}

std::string WideToUtf8(const std::wstring& text) {
    if (text.empty()) {
        return std::string();
    }
    const int length = static_cast<int>(text.size());
    const int needed = WideCharToMultiByte(CP_UTF8, 0, text.data(), length,
                                           nullptr, 0, nullptr, nullptr);
    if (needed <= 0) {
        return std::string();
    }
    std::string result(static_cast<size_t>(needed), '\0');
    if (WideCharToMultiByte(CP_UTF8, 0, text.data(), length, &result[0], needed,
                            nullptr, nullptr) <= 0) {
        return std::string();
    }
    return result;
}

// OpenClipboard может кратковременно не открыться, если буфер занят другим
// процессом: до 5 попыток с задержкой 20 мс.
bool OpenClipboardWithRetry() {
    for (int attempt = 0; attempt < kClipboardRetries; ++attempt) {
        if (OpenClipboard(nullptr) != FALSE) {
            return true;
        }
        Sleep(kClipboardRetryDelayMs);
    }
    return false;
}

// Читает CF_UNICODETEXT; hasText == false, если текста в буфере нет.
bool ReadClipboardText(std::wstring& text, bool& hasText) {
    text.clear();
    hasText = false;

    if (!OpenClipboardWithRetry()) {
        return false;
    }

    HANDLE handle = GetClipboardData(CF_UNICODETEXT);
    if (handle == nullptr) {
        CloseClipboard();
        return true;
    }

    const SIZE_T bytes = GlobalSize(handle);
    const wchar_t* pointer = static_cast<const wchar_t*>(GlobalLock(handle));
    if (pointer == nullptr) {
        CloseClipboard();
        return false;
    }

    // Длину ограничиваем размером блока, не доверяя нулю внутри него.
    const size_t maxChars = static_cast<size_t>(bytes) / sizeof(wchar_t);
    size_t length = 0;
    while (length < maxChars && pointer[length] != L'\0') {
        ++length;
    }
    text.assign(pointer, length);

    GlobalUnlock(handle);
    CloseClipboard();
    hasText = true;
    return true;
}

// Пишет CF_UNICODETEXT (EmptyClipboard + SetClipboardData).
bool WriteClipboardText(const std::wstring& text) {
    const size_t bytes = (text.size() + 1) * sizeof(wchar_t);
    HGLOBAL memory = GlobalAlloc(GMEM_MOVEABLE, bytes);
    if (memory == nullptr) {
        return false;
    }

    void* destination = GlobalLock(memory);
    if (destination == nullptr) {
        GlobalFree(memory);
        return false;
    }
    std::memcpy(destination, text.c_str(), bytes);
    GlobalUnlock(memory);

    if (!OpenClipboardWithRetry()) {
        GlobalFree(memory);
        return false;
    }
    if (!EmptyClipboard()) {
        CloseClipboard();
        GlobalFree(memory);
        return false;
    }
    if (SetClipboardData(CF_UNICODETEXT, memory) == nullptr) {
        CloseClipboard();
        GlobalFree(memory); // SetClipboardData при успехе передаёт память системе
        return false;
    }
    CloseClipboard();
    return true;
}

struct ClipboardSnapshot {
    bool hadText;
    std::wstring text;

    ClipboardSnapshot() : hadText(false) {}
};

// Отправляет Ctrl+<keyVk> одним пакетом: Ctrl вниз, клавиша вниз, клавиша
// вверх, Ctrl вверх. Заполняем wVk и скан-код (MapVirtualKey): скан-коды
// нужны, чтобы комбинация доходила до игр и Electron.
bool SendCtrlCombo(BYTE keyVk) {
    INPUT inputs[4] = {};

    inputs[0].type = INPUT_KEYBOARD;
    inputs[0].ki.wVk = VK_CONTROL;
    inputs[0].ki.wScan = static_cast<WORD>(MapVirtualKeyW(VK_CONTROL, MAPVK_VK_TO_VSC));
    inputs[0].ki.dwFlags = 0;

    inputs[1].type = INPUT_KEYBOARD;
    inputs[1].ki.wVk = keyVk;
    inputs[1].ki.wScan = static_cast<WORD>(MapVirtualKeyW(keyVk, MAPVK_VK_TO_VSC));
    inputs[1].ki.dwFlags = 0;

    inputs[2] = inputs[1];
    inputs[2].ki.dwFlags = KEYEVENTF_KEYUP;

    inputs[3] = inputs[0];
    inputs[3].ki.dwFlags = KEYEVENTF_KEYUP;

    if (SendInput(4, inputs, sizeof(INPUT)) != 4) {
        // Если SendInput вставил только часть событий, могли остаться зажатые
        // клавиши. Отправляем KEYUP в обратном порядке: сначала клавиша, потом Ctrl.
        INPUT releases[2] = {inputs[2], inputs[3]};
        SendInput(2, releases, sizeof(INPUT));
        return false;
    }
    return true;
}

// URL-encoding по RFC 3986: unreserved-байты как есть, пробел — %20, остальное — %XX.
std::string UrlEncode(const std::string& utf8) {
    static const char kHex[] = "0123456789ABCDEF";
    std::string result;
    result.reserve(utf8.size() * 3);

    for (size_t i = 0; i < utf8.size(); ++i) {
        const unsigned char c = static_cast<unsigned char>(utf8[i]);
        const bool unreserved =
            (c >= 'A' && c <= 'Z') || (c >= 'a' && c <= 'z') ||
            (c >= '0' && c <= '9') || c == '-' || c == '_' || c == '.' || c == '~';
        if (unreserved) {
            result.push_back(static_cast<char>(c));
        } else if (c == ' ') {
            result += "%20";
        } else {
            result.push_back('%');
            result.push_back(kHex[(c >> 4) & 0x0F]);
            result.push_back(kHex[c & 0x0F]);
        }
    }
    return result;
}

// RAII-обёртка для HINTERNET: WinHttpCloseHandle подходит для session/connect/request.
struct WinHttpHandle {
    HINTERNET handle;

    explicit WinHttpHandle(HINTERNET value = nullptr) : handle(value) {}
    ~WinHttpHandle() {
        if (handle != nullptr) {
            WinHttpCloseHandle(handle);
        }
    }

    WinHttpHandle(const WinHttpHandle&) = delete;
    WinHttpHandle& operator=(const WinHttpHandle&) = delete;
};

std::string Win32ErrorText(const char* what, DWORD error) {
    return std::string(what) + " failed, GetLastError=" + std::to_string(error);
}

// Синхронный HTTPS GET к translate.googleapis.com.
bool HttpGet(const std::wstring& path, std::string& response, const DebugLog& log) {
    response.clear();

    WinHttpHandle session(WinHttpOpen(kUserAgent, WINHTTP_ACCESS_TYPE_DEFAULT_PROXY,
                                      WINHTTP_NO_PROXY_NAME, WINHTTP_NO_PROXY_BYPASS, 0));
    if (session.handle == nullptr) {
        log.Write(Win32ErrorText("WinHttpOpen", GetLastError()));
        return false;
    }

    // Таймауты: resolve, connect, send, receive — по ~5 секунд.
    if (!WinHttpSetTimeouts(session.handle, kHttpTimeoutMs, kHttpTimeoutMs,
                            kHttpTimeoutMs, kHttpTimeoutMs)) {
        log.Write(Win32ErrorText("WinHttpSetTimeouts", GetLastError()));
        return false;
    }

    WinHttpHandle connection(WinHttpConnect(session.handle, kTranslateHost,
                                            INTERNET_DEFAULT_HTTPS_PORT, 0));
    if (connection.handle == nullptr) {
        log.Write(Win32ErrorText("WinHttpConnect", GetLastError()));
        return false;
    }

    WinHttpHandle request(WinHttpOpenRequest(connection.handle, L"GET", path.c_str(),
                                             nullptr, WINHTTP_NO_REFERER,
                                             WINHTTP_DEFAULT_ACCEPT_TYPES,
                                             WINHTTP_FLAG_SECURE));
    if (request.handle == nullptr) {
        log.Write(Win32ErrorText("WinHttpOpenRequest", GetLastError()));
        return false;
    }

    if (!WinHttpSendRequest(request.handle, WINHTTP_NO_ADDITIONAL_HEADERS, 0,
                            WINHTTP_NO_REQUEST_DATA, 0, 0, 0)) {
        log.Write(Win32ErrorText("WinHttpSendRequest", GetLastError()));
        return false;
    }

    if (!WinHttpReceiveResponse(request.handle, nullptr)) {
        log.Write(Win32ErrorText("WinHttpReceiveResponse", GetLastError()));
        return false;
    }

    DWORD status = 0;
    DWORD statusSize = sizeof(status);
    if (!WinHttpQueryHeaders(request.handle,
                             WINHTTP_QUERY_STATUS_CODE | WINHTTP_QUERY_FLAG_NUMBER,
                             WINHTTP_HEADER_NAME_BY_INDEX, &status, &statusSize,
                             WINHTTP_NO_HEADER_INDEX)) {
        log.Write(Win32ErrorText("WinHttpQueryHeaders", GetLastError()));
        return false;
    }
    if (status != 200) {
        log.Write("HTTP status " + std::to_string(status));
        return false;
    }

    std::string body;
    char buffer[4096];
    for (;;) {
        DWORD read = 0;
        if (!WinHttpReadData(request.handle, buffer, static_cast<DWORD>(sizeof(buffer)),
                             &read)) {
            log.Write(Win32ErrorText("WinHttpReadData", GetLastError()));
            return false;
        }
        if (read == 0) {
            break;
        }
        if (body.size() + read > kMaxResponseBytes) {
            log.Write("HTTP response is too large");
            return false;
        }
        body.append(buffer, read);
    }

    response.swap(body);
    log.Write("HTTP 200, response bytes=" + std::to_string(response.size()));
    return true;
}

int HexDigit(char c) {
    if (c >= '0' && c <= '9') {
        return c - '0';
    }
    if (c >= 'a' && c <= 'f') {
        return c - 'a' + 10;
    }
    if (c >= 'A' && c <= 'F') {
        return c - 'A' + 10;
    }
    return -1;
}

bool ParseHex4(const std::string& text, size_t position, unsigned int& value) {
    if (position + 4 > text.size()) {
        return false;
    }
    unsigned int result = 0;
    for (size_t i = 0; i < 4; ++i) {
        const int digit = HexDigit(text[position + i]);
        if (digit < 0) {
            return false;
        }
        result = (result << 4) | static_cast<unsigned int>(digit);
    }
    value = result;
    return true;
}

void AppendUtf8(std::string& out, unsigned int codePoint) {
    if (codePoint <= 0x7F) {
        out.push_back(static_cast<char>(codePoint));
    } else if (codePoint <= 0x7FF) {
        out.push_back(static_cast<char>(0xC0 | (codePoint >> 6)));
        out.push_back(static_cast<char>(0x80 | (codePoint & 0x3F)));
    } else if (codePoint <= 0xFFFF) {
        out.push_back(static_cast<char>(0xE0 | (codePoint >> 12)));
        out.push_back(static_cast<char>(0x80 | ((codePoint >> 6) & 0x3F)));
        out.push_back(static_cast<char>(0x80 | (codePoint & 0x3F)));
    } else {
        out.push_back(static_cast<char>(0xF0 | (codePoint >> 18)));
        out.push_back(static_cast<char>(0x80 | ((codePoint >> 12) & 0x3F)));
        out.push_back(static_cast<char>(0x80 | ((codePoint >> 6) & 0x3F)));
        out.push_back(static_cast<char>(0x80 | (codePoint & 0x3F)));
    }
}

bool IsJsonWhitespace(char c) {
    return c == ' ' || c == '\t' || c == '\r' || c == '\n';
}

size_t SkipJsonWhitespace(const std::string& text, size_t position) {
    while (position < text.size() && IsJsonWhitespace(text[position])) {
        ++position;
    }
    return position;
}

// Разбор JSON-строки с экранированием \", \\, \/, \b, \f, \n, \r, \t и \uXXXX.
bool ParseJsonString(const std::string& text, size_t& position, std::string& out) {
    out.clear();
    if (position >= text.size() || text[position] != '"') {
        return false;
    }
    ++position;

    while (position < text.size()) {
        const char c = text[position++];
        if (c == '"') {
            return true;
        }
        if (c != '\\') {
            out.push_back(c);
            continue;
        }
        if (position >= text.size()) {
            return false;
        }

        switch (text[position++]) {
        case '"':  out.push_back('"');  break;
        case '\\': out.push_back('\\'); break;
        case '/':  out.push_back('/');  break;
        case 'b':  out.push_back('\b'); break;
        case 'f':  out.push_back('\f'); break;
        case 'n':  out.push_back('\n'); break;
        case 'r':  out.push_back('\r'); break;
        case 't':  out.push_back('\t'); break;
        case 'u': {
            unsigned int unit = 0;
            if (!ParseHex4(text, position, unit)) {
                return false;
            }
            position += 4;
            unsigned int codePoint = unit;

            if (unit >= 0xD800 && unit <= 0xDBFF) {
                // Старший суррогат: за ним обязательна пара \uDC00..\uDFFF.
                if (position + 6 > text.size() ||
                    text[position] != '\\' || text[position + 1] != 'u') {
                    return false;
                }
                unsigned int low = 0;
                if (!ParseHex4(text, position + 2, low) ||
                    low < 0xDC00 || low > 0xDFFF) {
                    return false;
                }
                position += 6;
                codePoint = 0x10000u + ((unit - 0xD800u) << 10) + (low - 0xDC00u);
            } else if (unit >= 0xDC00 && unit <= 0xDFFF) {
                return false;
            }
            AppendUtf8(out, codePoint);
            break;
        }
        default:
            return false;
        }
    }
    return false;
}

// Пропуск одного JSON-значения: строка, массив, объект или примитив.
bool SkipJsonValue(const std::string& text, size_t& position, int depth = 0) {
    if (depth > 32) {
        return false;
    }
    position = SkipJsonWhitespace(text, position);
    if (position >= text.size()) {
        return false;
    }

    const char c = text[position];
    if (c == '"') {
        std::string ignored;
        return ParseJsonString(text, position, ignored);
    }
    if (c == '[' || c == '{') {
        const char closing = (c == '[') ? ']' : '}';
        ++position;
        position = SkipJsonWhitespace(text, position);
        if (position < text.size() && text[position] == closing) {
            ++position;
            return true;
        }
        for (;;) {
            if (!SkipJsonValue(text, position, depth + 1)) {
                return false;
            }
            position = SkipJsonWhitespace(text, position);
            if (position >= text.size()) {
                return false;
            }
            if (text[position] == ',') {
                ++position;
                continue;
            }
            if (text[position] == closing) {
                ++position;
                return true;
            }
            return false;
        }
    }

    const size_t start = position;
    while (position < text.size() && !IsJsonWhitespace(text[position]) &&
           text[position] != ',' && text[position] != ']' && text[position] != '}') {
        ++position;
    }
    return position > start;
}

// Разбор ответа Google Translate вида [[["перевод","оригинал",...],...],...]:
// берём первый элемент каждого сегмента и склеиваем их в одну строку.
bool ParseAllTranslations(const std::string& response, std::string& translation) {
    translation.clear();

    const size_t arrayStart = response.find("[[[");
    if (arrayStart == std::string::npos) {
        return false;
    }

    size_t position = arrayStart + 3;
    std::string combined;

    for (;;) {
        position = SkipJsonWhitespace(response, position);
        std::string segment;
        if (!ParseJsonString(response, position, segment)) {
            return false;
        }
        combined += segment;

        for (;;) {
            position = SkipJsonWhitespace(response, position);
            if (position >= response.size()) {
                return false;
            }
            if (response[position] == ']') {
                ++position;
                break;
            }
            if (response[position] != ',') {
                return false;
            }
            ++position;
            if (!SkipJsonValue(response, position)) {
                return false;
            }
        }

        // После ']' — либо ',' и следующий сегмент, либо ']' — конец массива.
        position = SkipJsonWhitespace(response, position);
        if (position >= response.size()) {
            return false;
        }
        if (response[position] == ']') {
            break;
        }
        if (response[position] != ',') {
            return false;
        }
        ++position;
        position = SkipJsonWhitespace(response, position);
        if (position >= response.size() || response[position] != '[') {
            return false;
        }
        ++position;
    }

    if (combined.empty()) {
        return false;
    }
    translation.swap(combined);
    return true;
}

// Перевод RU -> EN через Google Translate.
bool TranslateText(const std::string& originalUtf8, std::string& translationUtf8,
                   const DebugLog& log) {
    translationUtf8.clear();
    if (originalUtf8.empty()) {
        return false;
    }

    const std::string encoded = UrlEncode(originalUtf8);
    const std::string asciiPath = std::string(kTranslatePathPrefix) + encoded;
    const std::wstring widePath = Utf8ToWide(asciiPath);
    if (widePath.empty()) {
        log.Write("translate: cannot convert URL to UTF-16");
        return false;
    }

    std::string response;
    if (!HttpGet(widePath, response, log)) {
        return false;
    }

    if (!ParseAllTranslations(response, translationUtf8) || translationUtf8.empty()) {
        translationUtf8.clear();
        log.Write("translate: response parse failed");
        return false;
    }
    return true;
}

// SELECT_COPY -> TRANSLATE -> REPLACE -> IDLE за одно нажатие F8.
// Повторный F8 во время работы игнорируется (state + debounce 200 мс).

enum class State {
    Idle,
    SelectCopy,
    Translate,
    Replace
};

class App {
public:
    explicit App(bool debug) {
        log_.Enable(debug);
    }

    DebugLog& log() {
        return log_;
    }

    void OnF8();

private:
    bool SelectAndCopy();
    bool ReplaceSelectedText(const std::string& translationUtf8);
    void RestoreSavedClipboard();
    void ResetToIdle();

    DebugLog log_;
    State state_ = State::Idle;
    ULONGLONG lastHotkeyTick_ = 0;

    std::string original_;
    ClipboardSnapshot savedClipboard_;
};

void App::OnF8() {
    const ULONGLONG now = GetTickCount64();
    if (now - lastHotkeyTick_ < kDebounceMs) {
        log_.Write("F8 ignored: debounce");
        return;
    }
    if (state_ != State::Idle) {
        log_.Write("F8 ignored: busy state");
        return;
    }
    lastHotkeyTick_ = now;

    original_.clear();
    savedClipboard_ = ClipboardSnapshot();

    state_ = State::SelectCopy;
    log_.Write("state IDLE -> SELECT_COPY");
    if (!SelectAndCopy()) {
        log_.Write("select/copy failed -> IDLE (input is not modified, clipboard restored)");
        RestoreSavedClipboard();
        ResetToIdle();
        lastHotkeyTick_ = GetTickCount64();
        return;
    }

    state_ = State::Translate;
    log_.Write("state SELECT_COPY -> TRANSLATE");
    std::string translation;
    if (!TranslateText(original_, translation, log_) || translation.empty()) {
        log_.Write("translate failed -> IDLE (input is not modified, clipboard restored)");
        RestoreSavedClipboard();
        ResetToIdle();
        lastHotkeyTick_ = GetTickCount64();
        return;
    }
    log_.Write("translate ok: " + std::to_string(translation.size()) + " UTF-8 bytes");

    state_ = State::Replace;
    log_.Write("state TRANSLATE -> REPLACE");
    if (ReplaceSelectedText(translation)) {
        log_.Write("replace ok; waiting for user Enter/Send");
    } else {
        log_.Write("replace failed -> IDLE");
    }

    ResetToIdle();
    lastHotkeyTick_ = GetTickCount64();
}

// SELECT_COPY: снимок буфера, Ctrl+A, Ctrl+C, проверка и чтение текста.
bool App::SelectAndCopy() {
    // Старый текст сохраняем до Ctrl+C, чтобы вернуть его после вставки перевода.
    if (!ReadClipboardText(savedClipboard_.text, savedClipboard_.hadText)) {
        log_.Write("select/copy: clipboard is busy (old value snapshot)");
        return false;
    }

    const DWORD sequenceBefore = GetClipboardSequenceNumber();

    if (!SendCtrlCombo(kVkA)) {
        const DWORD error = GetLastError();
        log_.Write("select/copy: SendInput(Ctrl+A) failed, GetLastError=" +
                   std::to_string(error));
        return false;
    }
    Sleep(kDelayAfterSelectMs);

    if (!SendCtrlCombo(kVkC)) {
        const DWORD error = GetLastError();
        log_.Write("select/copy: SendInput(Ctrl+C) failed, GetLastError=" +
                   std::to_string(error));
        return false;
    }
    Sleep(kDelayAfterCopyMs);

    // Если Ctrl+C не изменил буфер (пустое поле, копирование не поддерживается
    // или заблокировано), не принимаем старое содержимое буфера за набранный текст.
    const DWORD sequenceAfter = GetClipboardSequenceNumber();
    if (sequenceBefore != 0 && sequenceAfter == sequenceBefore) {
        log_.Write("select/copy: clipboard was not updated by Ctrl+C");
        return false;
    }

    std::wstring capturedWide;
    bool hasText = false;
    if (!ReadClipboardText(capturedWide, hasText)) {
        log_.Write("select/copy: clipboard is busy (read after Ctrl+C)");
        return false;
    }
    if (!hasText || capturedWide.empty()) {
        log_.Write("select/copy: empty text");
        return false;
    }

    original_ = WideToUtf8(capturedWide);
    if (original_.empty()) {
        log_.Write("select/copy: UTF-16 -> UTF-8 conversion failed");
        return false;
    }

    log_.Write("select/copy ok: " + std::to_string(original_.size()) +
               " UTF-8 bytes; translating in the same F8 press");
    return true;
}

// REPLACE: перевод в буфер, Ctrl+A, Ctrl+V, восстановление буфера.
bool App::ReplaceSelectedText(const std::string& translationUtf8) {
    const std::wstring translationWide = Utf8ToWide(translationUtf8);
    if (translationWide.empty()) {
        log_.Write("replace: UTF-8 -> UTF-16 conversion failed");
        RestoreSavedClipboard();
        return false;
    }

    if (!WriteClipboardText(translationWide)) {
        log_.Write("replace: cannot put translation into clipboard");
        RestoreSavedClipboard();
        return false;
    }

    if (!SendCtrlCombo(kVkA)) {
        const DWORD error = GetLastError();
        log_.Write("replace: SendInput(Ctrl+A) failed, GetLastError=" +
                   std::to_string(error));
        RestoreSavedClipboard();
        return false;
    }
    Sleep(kDelayAfterSelectMs);

    if (!SendCtrlCombo(kVkV)) {
        const DWORD error = GetLastError();
        log_.Write("replace: SendInput(Ctrl+V) failed, GetLastError=" +
                   std::to_string(error));
        Sleep(kDelayBeforeRestoreMs);
        RestoreSavedClipboard();
        return false;
    }

    // 80 + 100 мс: приложению нужно успеть прочитать буфер до восстановления.
    Sleep(kDelayAfterPasteMs);
    Sleep(kDelayBeforeRestoreMs);

    RestoreSavedClipboard();
    return true;
}

void App::RestoreSavedClipboard() {
    if (!savedClipboard_.hadText) {
        log_.Write("clipboard: old value had no CF_UNICODETEXT, restore skipped");
        return;
    }
    if (WriteClipboardText(savedClipboard_.text)) {
        log_.Write("clipboard: old CF_UNICODETEXT restored");
    } else {
        log_.Write("clipboard: restore failed (busy?)");
    }
}

void App::ResetToIdle() {
    state_ = State::Idle;
    original_.clear();
    savedClipboard_ = ClipboardSnapshot();
    log_.Write("state -> IDLE");
}

// Трей: message-only окно (HWND_MESSAGE) невидимо, не попадает в панель задач
// и Alt+Tab, но получает сообщения иконки и меню.
struct TrayState {
    App* app = nullptr;
    HWND hwnd = nullptr;
    HICON icon = nullptr;
    bool iconAdded = false;
    NOTIFYICONDATAW nid = {};
};

TrayState g_tray;

void RemoveTrayIcon() {
    if (g_tray.iconAdded && g_tray.hwnd != nullptr) {
        Shell_NotifyIconW(NIM_DELETE, &g_tray.nid);
        g_tray.iconAdded = false;
    }
    g_tray.hwnd = nullptr;
}

void ShowTrayMenu(HWND hwnd) {
    HMENU menu = CreatePopupMenu();
    if (menu == nullptr) {
        return;
    }
    AppendMenuW(menu, MF_STRING, kTrayExitCommand, kTrayExitText);

    POINT cursor = {};
    GetCursorPos(&cursor);

    // SetForegroundWindow перед TrackPopupMenu: иначе меню не закроется по клику вне.
    SetForegroundWindow(hwnd);
    TrackPopupMenu(menu, TPM_RIGHTBUTTON | TPM_BOTTOMALIGN, cursor.x, cursor.y, 0,
                   hwnd, nullptr);
    PostMessageW(hwnd, WM_NULL, 0, 0);
    DestroyMenu(menu);
}

LRESULT CALLBACK TrayWndProc(HWND hwnd, UINT message, WPARAM wParam, LPARAM lParam) {
    switch (message) {
    case kTrayCallbackMessage:
        if (lParam == WM_RBUTTONUP) {
            ShowTrayMenu(hwnd);
        }
        return 0;

    case WM_COMMAND:
        if (LOWORD(wParam) == kTrayExitCommand) {
            if (g_tray.app != nullptr) {
                g_tray.app->log().Write("tray exit selected");
            }
            DestroyWindow(hwnd);
        }
        return 0;

    case WM_DESTROY:
        RemoveTrayIcon();
        PostQuitMessage(0);
        return 0;

    default:
        return DefWindowProcW(hwnd, message, wParam, lParam);
    }
}

// Создаёт скрытое message-only окно и добавляет иконку в трей.
bool RegisterTrayWindow(HINSTANCE instance, App& app) {
    g_tray = TrayState();
    g_tray.app = &app;

    WNDCLASSEXW windowClass = {};
    windowClass.cbSize = sizeof(windowClass);
    windowClass.lpfnWndProc = TrayWndProc;
    windowClass.hInstance = instance;
    windowClass.lpszClassName = kTrayClassName;
    if (RegisterClassExW(&windowClass) == 0 &&
        GetLastError() != ERROR_CLASS_ALREADY_EXISTS) {
        return false;
    }

    HWND hwnd = CreateWindowExW(0, kTrayClassName, L"", 0, 0, 0, 0, 0,
                                HWND_MESSAGE, nullptr, instance, nullptr);
    if (hwnd == nullptr) {
        return false;
    }
    g_tray.hwnd = hwnd;

    HICON icon = LoadIconW(nullptr, IDI_APPLICATION);
    if (icon == nullptr) {
        return false;
    }
    g_tray.icon = icon;

    NOTIFYICONDATAW& nid = g_tray.nid;
    nid = NOTIFYICONDATAW();
    nid.cbSize = sizeof(nid);
    nid.hWnd = hwnd;
    nid.uID = kTrayIconId;
    nid.uFlags = NIF_ICON | NIF_MESSAGE | NIF_TIP;
    nid.uCallbackMessage = kTrayCallbackMessage;
    nid.hIcon = icon;
    lstrcpynW(nid.szTip, kTrayTooltip, ARRAYSIZE(nid.szTip));

    if (!Shell_NotifyIconW(NIM_ADD, &nid)) {
        return false;
    }
    g_tray.iconAdded = true;
    return true;
}

int RunApplication(HINSTANCE instance) {
    App app(HasDebugFlag());

    // F8: WM_HOTKEY приходит в очередь сообщений потока (hwnd = NULL).
    if (!RegisterHotKey(nullptr, kHotkeyTranslate, 0, VK_F8)) {
        app.log().Write("RegisterHotKey(F8) failed, exit silently");
        return 0;
    }

    // Запасной выход Ctrl+Alt+F12, без MOD_NOREPEAT — хоткей на короткое нажатие,
    // как и F8. Если он занят, остаётся пункт «Выход» в меню трея.
    const bool exitHotkeyRegistered =
        RegisterHotKey(nullptr, kHotkeyExit, MOD_CONTROL | MOD_ALT, VK_F12) != FALSE;
    if (!exitHotkeyRegistered) {
        app.log().Write("RegisterHotKey(Ctrl+Alt+F12) failed, tray exit remains available");
    }

    if (!RegisterTrayWindow(instance, app)) {
        app.log().Write("tray init failed (window/icon/NIM_ADD), exit silently");
        if (g_tray.hwnd != nullptr) {
            DestroyWindow(g_tray.hwnd); // WM_DESTROY: RemoveTrayIcon + PostQuitMessage
        }
        UnregisterHotKey(nullptr, kHotkeyTranslate);
        if (exitHotkeyRegistered) {
            UnregisterHotKey(nullptr, kHotkeyExit);
        }
        g_tray = TrayState();
        return 0;
    }

    app.log().Write("started: F8 = translate, tray menu = exit, Ctrl+Alt+F12 = exit");

    // Единый цикл сообщений: WM_HOTKEY (hwnd = NULL) и сообщения окна трея.
    MSG message = {};
    BOOL getResult = 0;
    while ((getResult = GetMessageW(&message, nullptr, 0, 0)) > 0) {
        if (message.message == WM_HOTKEY) {
            if (message.wParam == static_cast<WPARAM>(kHotkeyExit)) {
                app.log().Write("exit hotkey pressed");
                if (g_tray.hwnd != nullptr) {
                    DestroyWindow(g_tray.hwnd);
                } else {
                    PostQuitMessage(0);
                }
            } else if (message.wParam == static_cast<WPARAM>(kHotkeyTranslate)) {
                app.OnF8();
            }
            continue;
        }
        DispatchMessageW(&message);
    }

    if (getResult == -1) {
        app.log().Write("GetMessage failed");
    }

    // Если цикл завершился не через WM_DESTROY, иконку всё равно нужно снять.
    RemoveTrayIcon();

    UnregisterHotKey(nullptr, kHotkeyTranslate);
    if (exitHotkeyRegistered) {
        UnregisterHotKey(nullptr, kHotkeyExit);
    }
    g_tray = TrayState();
    app.log().Write("stopped");
    return 0;
}

} // namespace

// MSVC (cl /SUBSYSTEM:WINDOWS) использует WinMain, MinGW с -municode — wWinMain.
#if defined(_MSC_VER)
int WINAPI WinMain(HINSTANCE hInstance, HINSTANCE /*hPrevInstance*/,
                   LPSTR /*lpCmdLine*/, int /*nCmdShow*/) {
    return RunApplication(hInstance);
}
#else
int WINAPI wWinMain(HINSTANCE hInstance, HINSTANCE /*hPrevInstance*/,
                    LPWSTR /*lpCmdLine*/, int /*nCmdShow*/) {
    return RunApplication(hInstance);
}
#endif