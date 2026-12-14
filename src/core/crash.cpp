#include "core/crash.hpp"

#include "core/files.hpp"
#include "core/scrub.hpp"

#include <algorithm>
#include <array>
#include <atomic>
#include <cerrno>
#include <chrono>
#include <cstdio>
#include <cstdlib>
#include <cstring>
#include <ctime>
#include <exception>
#include <format>
#include <stdexcept>
#include <thread>
#include <typeinfo>

#if __has_include(<cxxabi.h>)
#include <cxxabi.h>
#define ED_HAS_CXXABI 1
#endif

#ifdef _WIN32
#include <windows.h>
#include <dbghelp.h>
#include <csignal>
#include <process.h>
#else
#include <csignal>
#include <dlfcn.h>
#include <execinfo.h>
#include <fcntl.h>
#include <sys/utsname.h>
#ifdef __APPLE__
#include <sys/ucontext.h>
#else
#include <ucontext.h>
#endif
#include <unistd.h>
#endif
#ifdef __APPLE__
#include <mach/mach.h>
#include <pthread.h>
#include <sys/sysctl.h>
#else
#ifndef _WIN32
#include <pthread.h>
#endif
#endif

#ifndef EDITOR_VERSION
#define EDITOR_VERSION "dev"
#endif
#ifndef EDITOR_COMMIT
#define EDITOR_COMMIT "unknown"
#endif

namespace fs = std::filesystem;

namespace ed::crash {

namespace {

// what install() prepares: the handler only reads it
struct State {
	char kind[16] = "";
	char os[200] = "";
	char gpu[300] = "";
	char executable[600] = "";
	int64_t started = 0;
#ifdef _WIN32
	wchar_t dir[1024] = L"";
#else
	char dir[1024] = "";
#endif
	char home[512] = ""; // module paths under it are written "~/..."
};
State g_state;
StaticInfo g_static;
std::atomic<bool> g_installed{ false };
std::atomic<bool> g_reported{ false }; // a report was written (std::terminate): the abort that follows adds none
std::atomic<int> g_busy{ 0 };
std::atomic<ErrorHook> g_error_hook{ nullptr };
// a deliberate crash with ODIN_CRASH_TEST_QUIET=1: the report written, then _exit() instead of the
// default action, so the system's crash reporter (macOS "quit unexpectedly") is not involved
std::atomic<bool> g_quiet_exit{ false };

void copy(char* out, size_t size, std::string_view text) {
	const size_t n = std::min(size - 1, text.size());
	std::memcpy(out, text.data(), n);
	out[n] = '\0';
}

int64_t now_seconds() { return static_cast<int64_t>(std::time(nullptr)); }

// days since 1970-01-01 -> y/m/d (Howard Hinnant's civil_from_days): arithmetic only
void civil(int64_t days, int& y, unsigned& m, unsigned& d) {
	days += 719468;
	const int64_t era = (days >= 0 ? days : days - 146096) / 146097;
	const unsigned doe = static_cast<unsigned>(days - era * 146097);
	const unsigned yoe = (doe - doe / 1460 + doe / 36524 - doe / 146096) / 365;
	const unsigned doy = doe - (365 * yoe + yoe / 4 - yoe / 100);
	const unsigned mp = (5 * doy + 2) / 153;
	d = doy - (153 * mp + 2) / 5 + 1;
	m = mp < 10 ? mp + 3 : mp - 9;
	y = static_cast<int>(yoe + era * 400 + (m <= 2 ? 1 : 0));
}

// digits without printf (the handler)
void put_num(char*& p, char* end, uint64_t value, int width) {
	char digits[24];
	int n = 0;
	do {
		digits[n++] = static_cast<char>('0' + value % 10);
		value /= 10;
	} while (value && n < 24);
	while (n < width && n < 24) digits[n++] = '0';
	while (n > 0 && p < end) *p++ = digits[--n];
}

void put_str(char*& p, char* end, const char* s) {
	while (*s && p < end) *p++ = *s++;
}

const char* base_name(const char* path) {
	if (!path) return "?";
	const char* name = path;
	for (const char* p = path; *p; ++p)
		if (*p == '/' || *p == '\\') name = p + 1;
	return name;
}

// --- the report file ---------------------------------------------------------------------
#ifdef _WIN32
using Handle = HANDLE;
void sink_handle(const char* text, size_t size, void* context) {
	DWORD written = 0;
	WriteFile(static_cast<HANDLE>(context), text, static_cast<DWORD>(size), &written, nullptr);
}
// <dir>\<name><ext>
HANDLE create_in_dir(const char* name, const wchar_t* ext) {
	wchar_t path[1400];
	size_t n = 0;
	for (const wchar_t* d = g_state.dir; *d && n < 1300; ++d) path[n++] = *d;
	path[n++] = L'\\';
	for (const char* c = name; *c && n < 1390; ++c) path[n++] = static_cast<wchar_t>(*c);
	for (const wchar_t* e = ext; *e && n < 1398; ++e) path[n++] = *e;
	path[n] = L'\0';
	return CreateFileW(path, GENERIC_WRITE, 0, nullptr, CREATE_ALWAYS, FILE_ATTRIBUTE_NORMAL, nullptr);
}
#else
void sink_fd(const char* text, size_t size, void* context) {
	const int fd = static_cast<int>(reinterpret_cast<intptr_t>(context));
	while (size > 0) {
		const ssize_t n = ::write(fd, text, size);
		if (n <= 0) return;
		text += n;
		size -= static_cast<size_t>(n);
	}
}
int create_in_dir(const char* name) {
	char path[1400];
	char* p = path;
	char* end = path + sizeof(path) - 1;
	put_str(p, end, g_state.dir);
	put_str(p, end, "/");
	put_str(p, end, name);
	*p = '\0';
	return ::open(path, O_WRONLY | O_CREAT | O_TRUNC, 0600);
}
#endif

// --- symbols -------------------------------------------------------------------------------
#ifndef _WIN32
void resolve(void* pc, Frame& frame) {
	frame.pc = reinterpret_cast<uint64_t>(pc);
	Dl_info info{};
	if (dladdr(pc, &info) == 0) return;
	frame.module = info.dli_fname;
	frame.module_base = reinterpret_cast<uint64_t>(info.dli_fbase);
	if (info.dli_sname) {
		frame.symbol = info.dli_sname;
		frame.symbol_offset = frame.pc - reinterpret_cast<uint64_t>(info.dli_saddr);
	}
}
#else
// DbgHelp is not thread-safe: the handler is the only user, once
bool g_sym_ready = false;
void sym_init() {
	if (g_sym_ready) return;
	SymSetOptions(SYMOPT_UNDNAME | SYMOPT_DEFERRED_LOADS | SYMOPT_LOAD_LINES);
	g_sym_ready = SymInitialize(GetCurrentProcess(), nullptr, TRUE) != FALSE;
}
char g_module_names[64][MAX_PATH];
char g_symbol_names[64][256];
void resolve(uint64_t pc, int slot, Frame& frame) {
	frame.pc = pc;
	slot = slot % 64;
	HMODULE module = nullptr;
	if (GetModuleHandleExW(GET_MODULE_HANDLE_EX_FLAG_FROM_ADDRESS | GET_MODULE_HANDLE_EX_FLAG_UNCHANGED_REFCOUNT,
			reinterpret_cast<LPCWSTR>(pc), &module) && module) {
		frame.module_base = reinterpret_cast<uint64_t>(module);
		if (GetModuleFileNameA(module, g_module_names[slot], MAX_PATH)) frame.module = g_module_names[slot];
	}
	if (!g_sym_ready) return;
	alignas(SYMBOL_INFO) char buffer[sizeof(SYMBOL_INFO) + 256];
	auto* symbol = reinterpret_cast<SYMBOL_INFO*>(buffer);
	std::memset(buffer, 0, sizeof(buffer));
	symbol->SizeOfStruct = sizeof(SYMBOL_INFO);
	symbol->MaxNameLen = 255;
	DWORD64 displacement = 0;
	if (SymFromAddr(GetCurrentProcess(), pc, &displacement, symbol)) {
		copy(g_symbol_names[slot], sizeof(g_symbol_names[slot]), symbol->Name);
		frame.symbol = g_symbol_names[slot];
		frame.symbol_offset = displacement;
	}
}
#endif

void write_frames_here(Writer& out, int skip) {
#ifdef _WIN32
	void* pcs[62];
	const USHORT n = CaptureStackBackTrace(static_cast<DWORD>(skip), 62, pcs, nullptr);
	sym_init();
	for (USHORT i = 0; i < n; ++i) {
		Frame f;
		resolve(reinterpret_cast<uint64_t>(pcs[i]), i, f);
		write_frame(out, i, f);
	}
#else
	void* pcs[96];
	const int n = backtrace(pcs, 96);
	for (int i = skip; i < n; ++i) {
		Frame f;
		resolve(pcs[i], f);
		write_frame(out, i - skip, f);
	}
#endif
}

// a report of the current thread's stack (std::terminate, a fatal Raven error, abort on Windows)
void report_here(const Fault& fault, int skip) {
	char name[128];
	report_name(name, sizeof(name), fault.unix_seconds, g_state.kind, fault.pid);
#ifdef _WIN32
	const HANDLE file = create_in_dir(name, L"");
	if (file == INVALID_HANDLE_VALUE) return;
	{
		Writer out(sink_handle, file);
		write_header(out, fault);
		out.str("\nStack trace\n-----------\n");
		write_frames_here(out, skip);
		write_tail(out);
	}
	CloseHandle(file);
#else
	const int fd = create_in_dir(name);
	if (fd < 0) return;
	{
		Writer out(sink_fd, reinterpret_cast<void*>(static_cast<intptr_t>(fd)));
		write_header(out, fault);
		out.str("\nStack trace\n-----------\n");
		write_frames_here(out, skip);
		write_tail(out);
	}
	::close(fd);
#endif
}

Fault fault_now(const char* reason, const char* detail) {
	Fault f;
	f.reason = reason;
	f.detail = detail;
	f.unix_seconds = now_seconds();
#ifdef _WIN32
	f.pid = static_cast<long>(GetCurrentProcessId());
#else
	f.pid = static_cast<long>(::getpid());
#endif
	f.thread = log::thread_number();
	return f;
}

// --- std::terminate ------------------------------------------------------------------------
std::terminate_handler g_previous_terminate = nullptr;
char g_terminate_detail[600];

void on_terminate() {
	std::string detail = "called without an active exception";
	if (const std::exception_ptr e = std::current_exception()) {
		try {
			std::rethrow_exception(e);
		} catch (const std::exception& x) {
			std::string type = typeid(x).name();
#ifdef ED_HAS_CXXABI
			int status = 0;
			if (char* d = abi::__cxa_demangle(type.c_str(), nullptr, nullptr, &status)) {
				type = d;
				std::free(d);
			}
#endif
			detail = "uncaught " + type + ": " + x.what();
		} catch (...) {
			detail = "uncaught exception of an unknown type";
		}
	}
	copy(g_terminate_detail, sizeof(g_terminate_detail), scrub::all(detail));
	log::write(log::Level::Fatal, std::string("std::terminate: ") + g_terminate_detail);
	if (!g_reported.exchange(true)) report_here(fault_now("std::terminate", g_terminate_detail), 1);
	std::abort();
}

// --- signals / SEH -------------------------------------------------------------------------
#ifndef _WIN32
struct SignalName {
	int number;
	const char* text;
};
constexpr SignalName kSignals[] = {
	{ SIGSEGV, "SIGSEGV (segmentation fault)" }, { SIGBUS, "SIGBUS (bus error)" }, { SIGILL, "SIGILL (illegal instruction)" },
	{ SIGFPE, "SIGFPE (arithmetic error)" }, { SIGABRT, "SIGABRT (abort)" }, { SIGTRAP, "SIGTRAP (trap)" }, { SIGSYS, "SIGSYS (bad system call)" },
};
struct sigaction g_previous[32];

uint64_t fault_pc(void* context) {
	if (!context) return 0;
	auto* uc = static_cast<ucontext_t*>(context);
#if defined(__APPLE__) && defined(__aarch64__)
	return uc->uc_mcontext ? uc->uc_mcontext->__ss.__pc : 0;
#elif defined(__APPLE__) && defined(__x86_64__)
	return uc->uc_mcontext ? uc->uc_mcontext->__ss.__rip : 0;
#elif defined(__linux__) && defined(__x86_64__)
	return static_cast<uint64_t>(uc->uc_mcontext.gregs[REG_RIP]);
#elif defined(__linux__) && defined(__aarch64__)
	return uc->uc_mcontext.pc;
#else
	(void)uc;
	return 0;
#endif
}

void on_signal(int number, siginfo_t* info, void* context) {
	if (g_busy.exchange(1) != 0) {
		// another thread is writing the report: it ends the process
		for (;;) ::pause();
	}
	::alarm(10); // a symbol lookup that never returns still ends the process
	if (!(number == SIGABRT && g_reported.load())) {
		const char* reason = "signal";
		for (const SignalName& s : kSignals)
			if (s.number == number) reason = s.text;
		Fault fault = fault_now(reason, "");
		if (info && number != SIGABRT && number != SIGTRAP) {
			fault.address = reinterpret_cast<uint64_t>(info->si_addr);
			fault.has_address = true;
		}
		char name[128];
		report_name(name, sizeof(name), fault.unix_seconds, g_state.kind, fault.pid);
		const int fd = create_in_dir(name);
		if (fd >= 0) {
			{
				Writer out(sink_fd, reinterpret_cast<void*>(static_cast<intptr_t>(fd)));
				write_header(out, fault);
				out.str("\nStack trace\n-----------\n");
				int index = 0;
				if (const uint64_t pc = fault_pc(context)) {
					Frame f;
					resolve(reinterpret_cast<void*>(pc), f);
					write_frame(out, index++, f);
					out.str("    (the frames of the signal handler follow, then the caller's)\n");
				}
				void* pcs[96];
				const int n = backtrace(pcs, 96);
				for (int i = 0; i < n; ++i) {
					Frame f;
					resolve(pcs[i], f);
					write_frame(out, index++, f);
				}
				write_tail(out);
			}
			::close(fd);
		}
		// stderr too: a terminal or a launcher's log keeps it
		const char note[] = "odin: crashed; a report was written to the logs/crashes folder of the configuration\n";
		sink_fd(note, sizeof(note) - 1, reinterpret_cast<void*>(static_cast<intptr_t>(2)));
	}
	if (g_quiet_exit.load()) ::_exit(128 + number);
	// what was there before (the default: the process ends, a core / the system's crash reporter)
	if (number > 0 && number < 32) sigaction(number, &g_previous[number], nullptr);
	else signal(number, SIG_DFL);
	g_busy.store(0);
	::raise(number);
}

alignas(16) char g_alt_stack[128 * 1024];

void install_signals() {
	stack_t stack{};
	stack.ss_sp = g_alt_stack;
	stack.ss_size = sizeof(g_alt_stack);
	stack.ss_flags = 0;
	sigaltstack(&stack, nullptr);
	struct sigaction action{};
	action.sa_sigaction = &on_signal;
	sigemptyset(&action.sa_mask);
	action.sa_flags = SA_SIGINFO | SA_ONSTACK;
	for (const SignalName& s : kSignals) sigaction(s.number, &action, s.number < 32 ? &g_previous[s.number] : nullptr);
	// backtrace() loads its unwinder on first use (an allocation): done now, not in the handler
	void* warm[4];
	(void)backtrace(warm, 4);
}
#else
const char* exception_name(DWORD code) {
	switch (code) {
	case EXCEPTION_ACCESS_VIOLATION: return "EXCEPTION_ACCESS_VIOLATION";
	case EXCEPTION_ARRAY_BOUNDS_EXCEEDED: return "EXCEPTION_ARRAY_BOUNDS_EXCEEDED";
	case EXCEPTION_DATATYPE_MISALIGNMENT: return "EXCEPTION_DATATYPE_MISALIGNMENT";
	case EXCEPTION_FLT_DIVIDE_BY_ZERO: return "EXCEPTION_FLT_DIVIDE_BY_ZERO";
	case EXCEPTION_ILLEGAL_INSTRUCTION: return "EXCEPTION_ILLEGAL_INSTRUCTION";
	case EXCEPTION_IN_PAGE_ERROR: return "EXCEPTION_IN_PAGE_ERROR";
	case EXCEPTION_INT_DIVIDE_BY_ZERO: return "EXCEPTION_INT_DIVIDE_BY_ZERO";
	case EXCEPTION_PRIV_INSTRUCTION: return "EXCEPTION_PRIV_INSTRUCTION";
	case EXCEPTION_STACK_OVERFLOW: return "EXCEPTION_STACK_OVERFLOW";
	case 0xC0000409: return "STATUS_STACK_BUFFER_OVERRUN (fail fast)";
	case 0xE06D7363: return "C++ exception (MSVC)";
	case 0x20474343: return "C++ exception (GCC)";
	default: return "unhandled exception";
	}
}

LPTOP_LEVEL_EXCEPTION_FILTER g_previous_filter = nullptr;
char g_detail[128];

LONG WINAPI on_exception(EXCEPTION_POINTERS* pointers) {
	if (g_busy.exchange(1) != 0) {
		Sleep(INFINITE);
		return EXCEPTION_CONTINUE_SEARCH;
	}
	const EXCEPTION_RECORD* record = pointers ? pointers->ExceptionRecord : nullptr;
	Fault fault = fault_now(record ? exception_name(record->ExceptionCode) : "unhandled exception", "");
	if (record) {
		char* p = g_detail;
		char* end = g_detail + sizeof(g_detail) - 1;
		put_str(p, end, "code 0x");
		static const char kHex[] = "0123456789abcdef";
		for (int shift = 28; shift >= 0; shift -= 4) *p++ = kHex[(record->ExceptionCode >> shift) & 0xF];
		if (record->ExceptionCode == EXCEPTION_ACCESS_VIOLATION && record->NumberParameters >= 2) {
			put_str(p, end, record->ExceptionInformation[0] == 0 ? ", read" : record->ExceptionInformation[0] == 1 ? ", write" : ", execute");
			fault.address = record->ExceptionInformation[1];
			fault.has_address = true;
		}
		*p = '\0';
		fault.detail = g_detail;
	}
	char name[128];
	report_name(name, sizeof(name), fault.unix_seconds, g_state.kind, fault.pid);
	const HANDLE file = create_in_dir(name, L"");
	if (file != INVALID_HANDLE_VALUE) {
		{
			Writer out(sink_handle, file);
			write_header(out, fault);
			out.str("\nStack trace\n-----------\n");
			sym_init();
			if (pointers && pointers->ContextRecord) {
				CONTEXT context = *pointers->ContextRecord;
				STACKFRAME64 frame{};
				DWORD machine = 0;
#if defined(_M_X64) || defined(__x86_64__)
				machine = IMAGE_FILE_MACHINE_AMD64;
				frame.AddrPC.Offset = context.Rip;
				frame.AddrStack.Offset = context.Rsp;
				frame.AddrFrame.Offset = context.Rbp;
#elif defined(_M_ARM64) || defined(__aarch64__)
				machine = IMAGE_FILE_MACHINE_ARM64;
				frame.AddrPC.Offset = context.Pc;
				frame.AddrStack.Offset = context.Sp;
				frame.AddrFrame.Offset = context.Fp;
#endif
				frame.AddrPC.Mode = frame.AddrStack.Mode = frame.AddrFrame.Mode = AddrModeFlat;
				for (int i = 0; machine && i < 64; ++i) {
					if (!StackWalk64(machine, GetCurrentProcess(), GetCurrentThread(), &frame, &context, nullptr, SymFunctionTableAccess64,
							SymGetModuleBase64, nullptr))
						break;
					if (frame.AddrPC.Offset == 0) break;
					Frame f;
					resolve(frame.AddrPC.Offset, i, f);
					write_frame(out, i, f);
				}
			}
			write_tail(out);
		}
		CloseHandle(file);
	}
	// the minidump beside it (stays on this machine; Help: Report a Problem… leaves it out)
	const size_t name_size = std::strlen(name);
	if (name_size > 4) name[name_size - 4] = '\0'; // <time>_<kind>_<pid>.dmp beside the .txt
	const HANDLE dump = create_in_dir(name, L".dmp");
	if (dump != INVALID_HANDLE_VALUE) {
		MINIDUMP_EXCEPTION_INFORMATION info{};
		info.ThreadId = GetCurrentThreadId();
		info.ExceptionPointers = pointers;
		info.ClientPointers = FALSE;
		MiniDumpWriteDump(GetCurrentProcess(), GetCurrentProcessId(), dump, static_cast<MINIDUMP_TYPE>(MiniDumpNormal | MiniDumpWithThreadInfo),
			pointers ? &info : nullptr, nullptr, nullptr);
		CloseHandle(dump);
	}
	g_reported.store(true);
	g_busy.store(0);
	if (g_quiet_exit.load()) TerminateProcess(GetCurrentProcess(), 3); // tests: no Windows Error Reporting
	if (g_previous_filter) return g_previous_filter(pointers);
	return EXCEPTION_CONTINUE_SEARCH;
}

void on_abort(int) {
	if (!g_reported.exchange(true)) report_here(fault_now("abort()", ""), 1);
	signal(SIGABRT, SIG_DFL);
	_exit(3);
}

void install_seh() {
	g_previous_filter = SetUnhandledExceptionFilter(&on_exception);
	ULONG guarantee = 64 * 1024; // room for the handler after a stack overflow
	SetThreadStackGuarantee(&guarantee);
	signal(SIGABRT, &on_abort);
	_set_abort_behavior(0, _WRITE_ABORT_MSG | _CALL_REPORTFAULT);
}
#endif

std::string read_text_file(const fs::path& path) {
	std::string text;
	files::read(path, text);
	return text;
}

} // namespace

// --- Writer --------------------------------------------------------------------------------
Writer& Writer::str(const char* text) { return text ? str(text, std::strlen(text)) : *this; }

Writer& Writer::str(const char* text, size_t size) {
	for (size_t i = 0; i < size; ++i) ch(text[i]);
	return *this;
}

Writer& Writer::ch(char c) {
	if (size_ == sizeof(buffer_)) flush();
	buffer_[size_++] = c;
	column_ = c == '\n' ? 0 : column_ + 1;
	return *this;
}

Writer& Writer::dec(int64_t value) {
	char digits[24];
	int n = 0;
	const bool negative = value < 0;
	uint64_t v = negative ? static_cast<uint64_t>(-(value + 1)) + 1 : static_cast<uint64_t>(value);
	do {
		digits[n++] = static_cast<char>('0' + v % 10);
		v /= 10;
	} while (v);
	if (negative) ch('-');
	while (n > 0) ch(digits[--n]);
	return *this;
}

Writer& Writer::hex(uint64_t value, int min_digits) {
	static const char kHex[] = "0123456789abcdef";
	char digits[16];
	int n = 0;
	do {
		digits[n++] = kHex[value & 0xF];
		value >>= 4;
	} while (value && n < 16);
	while (n < min_digits && n < 16) digits[n++] = '0';
	str("0x");
	while (n > 0) ch(digits[--n]);
	return *this;
}

Writer& Writer::pad(size_t column) {
	do ch(' ');
	while (column_ < column);
	return *this;
}

void Writer::flush() {
	if (size_ && sink_) sink_(buffer_, size_, context_);
	size_ = 0;
}

// --- formatting ----------------------------------------------------------------------------
void set_static(const StaticInfo& info) { g_static = info; }

void utc_text(char* out, size_t size, int64_t t) {
	if (size == 0) return;
	int y = 0;
	unsigned m = 0, d = 0;
	const int64_t days = t >= 0 ? t / 86400 : (t - 86399) / 86400;
	const int64_t secs = t - days * 86400;
	civil(days, y, m, d);
	char* p = out;
	char* end = out + size - 1;
	put_num(p, end, static_cast<uint64_t>(y), 4);
	put_str(p, end, "-");
	put_num(p, end, m, 2);
	put_str(p, end, "-");
	put_num(p, end, d, 2);
	put_str(p, end, " ");
	put_num(p, end, static_cast<uint64_t>(secs / 3600), 2);
	put_str(p, end, ":");
	put_num(p, end, static_cast<uint64_t>(secs / 60 % 60), 2);
	put_str(p, end, ":");
	put_num(p, end, static_cast<uint64_t>(secs % 60), 2);
	*p = '\0';
}

void report_name(char* out, size_t size, int64_t t, const char* kind, long pid) {
	char when[32];
	utc_text(when, sizeof(when), t);
	for (char* c = when; *c; ++c)
		if (*c == ' ') *c = '_';
		else if (*c == ':') *c = '-';
	char* p = out;
	char* end = out + size - 1;
	put_str(p, end, when);
	put_str(p, end, "_");
	put_str(p, end, kind && *kind ? kind : "odin");
	put_str(p, end, "_");
	put_num(p, end, static_cast<uint64_t>(pid < 0 ? 0 : pid), 1);
	put_str(p, end, ".txt");
	*p = '\0';
}

void write_header(Writer& out, const Fault& fault) {
	char when[32];
	utc_text(when, sizeof(when), fault.unix_seconds);
	out.str("Odin crash report\n=================\n");
	out.str("What:        ").str(fault.reason);
	if (fault.has_address) out.str(" at ").hex(fault.address);
	out.ch('\n');
	if (fault.detail && *fault.detail) out.str("Detail:      ").str(fault.detail).ch('\n');
	out.str("Process:     ").str(g_static.kind).str(" (pid ").dec(fault.pid).str(", thread t").dec(fault.thread).str(")\n");
	out.str("Time:        ").str(when).str(" UTC");
	if (g_static.started > 0 && fault.unix_seconds >= g_static.started) {
		const int64_t up = fault.unix_seconds - g_static.started;
		out.str(" (up ").dec(up / 3600).str("h ").dec(up / 60 % 60).str("m ").dec(up % 60).str("s)");
	}
	out.ch('\n');
	out.str("Version:     odin-editor ").str(g_static.version).str(" (commit ").str(g_static.commit).str(")\n");
	out.str("OS:          ").str(g_static.os).ch('\n');
	out.str("Arch:        ").str(g_static.arch).ch('\n');
	out.str("GPU:         ").str(g_static.gpu && *g_static.gpu ? g_static.gpu : "(not known)").ch('\n');
	out.str("Executable:  ").str(g_static.executable).ch('\n');
}

void write_frame(Writer& out, int index, const Frame& f) {
	out.ch('#').dec(index);
	out.pad(5).hex(f.pc, 16).str("  ");
	out.str(base_name(f.module));
	if (f.module_base) out.str(" + ").hex(f.pc - f.module_base);
	if (f.symbol) out.str("  ").str(f.symbol).str(" + ").dec(static_cast<int64_t>(f.symbol_offset));
	out.ch('\n');
}

void write_tail(Writer& out, int log_lines) {
	auto line = [](const char* text, size_t size, void* context) {
		auto* w = static_cast<Writer*>(context);
		w->str("  ").str(text, size).ch('\n');
	};
	out.str("\nModules\n-------\n  executable: ");
	out.str(g_static.executable).ch('\n');
	out.str("\nBreadcrumbs (oldest first)\n--------------------------\n");
	log::dump_breadcrumbs(line, &out);
	out.str("\nLog (last lines)\n----------------\n");
	log::dump_tail(line, &out, log_lines);
	out.str("\n(end of report)\n");
}

// --- install -------------------------------------------------------------------------------
const char* version() { return EDITOR_VERSION; }
const char* commit() { return EDITOR_COMMIT; }

const char* arch() {
#if defined(__aarch64__) || defined(_M_ARM64)
	return "arm64";
#elif defined(__x86_64__) || defined(_M_X64)
	return "x86_64";
#elif defined(__i386__) || defined(_M_IX86)
	return "x86";
#else
	return "unknown";
#endif
}

std::string os_description() {
#ifdef _WIN32
	using RtlGetVersionFn = LONG(WINAPI*)(OSVERSIONINFOW*);
	OSVERSIONINFOW v{};
	v.dwOSVersionInfoSize = sizeof(v);
	if (const HMODULE ntdll = GetModuleHandleW(L"ntdll.dll")) {
		if (auto fn = reinterpret_cast<RtlGetVersionFn>(reinterpret_cast<void*>(GetProcAddress(ntdll, "RtlGetVersion")))) fn(&v);
	}
	return std::format("Windows {}.{}.{}", v.dwMajorVersion, v.dwMinorVersion, v.dwBuildNumber);
#else
	utsname u{};
	uname(&u);
#ifdef __APPLE__
	char product[64] = "";
	size_t size = sizeof(product);
	sysctlbyname("kern.osproductversion", product, &size, nullptr, 0);
	return std::format("macOS {} ({} {})", product, u.sysname, u.release);
#else
	std::string pretty;
	std::string text;
	if (files::read("/etc/os-release", text)) {
		const size_t at = text.find("PRETTY_NAME=");
		if (at != std::string::npos) {
			size_t end = text.find('\n', at);
			pretty = text.substr(at + 12, end == std::string::npos ? std::string::npos : end - at - 12);
			std::erase(pretty, '"');
		}
	}
	return std::format("{} ({} {})", pretty.empty() ? "Linux" : pretty, u.sysname, u.release);
#endif
#endif
}

fs::path crashes_dir() { return files::config_dir() / "logs" / "crashes"; }

bool installed() { return g_installed.load(); }

void install(const char* kind) {
	if (g_installed.exchange(true)) return;
	copy(g_state.kind, sizeof(g_state.kind), kind ? kind : "odin");
	const std::string home = files::home().string();
	copy(g_state.home, sizeof(g_state.home), home);
	scrub::set_home(home);
	{
		std::error_code ec;
		const fs::path real = fs::weakly_canonical(files::home(), ec);
		if (!ec) scrub::add_home_alias(real.string());
	}
	copy(g_state.os, sizeof(g_state.os), os_description());
	copy(g_state.executable, sizeof(g_state.executable), scrub::paths(files::executable_path().string()));
	g_state.started = now_seconds();
	std::error_code error;
	const fs::path dir = crashes_dir();
	fs::create_directories(dir, error);
#ifdef _WIN32
	const std::wstring w = dir.wstring();
	wcsncpy(g_state.dir, w.c_str(), std::size(g_state.dir) - 1);
#else
	copy(g_state.dir, sizeof(g_state.dir), dir.string());
#endif
	StaticInfo info;
	info.kind = g_state.kind;
	info.version = version();
	info.commit = commit();
	info.os = g_state.os;
	info.arch = arch();
	info.gpu = g_state.gpu;
	info.executable = g_state.executable;
	info.started = g_state.started;
	set_static(info);
	g_previous_terminate = std::set_terminate(&on_terminate);
#ifdef _WIN32
	install_seh();
#else
	install_signals();
#endif
}

void set_gpu(std::string_view gpu) {
	copy(g_state.gpu, sizeof(g_state.gpu), gpu);
	log::info(std::string("GPU: ") + g_state.gpu);
}

void note_fatal(std::string_view what) {
	static char detail[400];
	copy(detail, sizeof(detail), scrub::all(what));
	log::write(log::Level::Fatal, detail);
	if (g_installed.load() && !g_reported.exchange(true)) report_here(fault_now("fatal error", detail), 1);
}

// --- after the crash -----------------------------------------------------------------------
std::vector<Report> reports() {
	std::vector<Report> out;
	std::error_code error;
	for (const auto& entry : fs::directory_iterator(crashes_dir(), error)) {
		const fs::path& p = entry.path();
		if (p.extension() != ".txt") continue;
		const std::string name = p.stem().string(); // 2026-12-07_10-11-12_editor_1234
		const size_t a = name.find('_', 11);
		const size_t b = a == std::string::npos ? a : name.find('_', a + 1);
		if (a == std::string::npos || b == std::string::npos || a < 19) continue;
		Report r;
		r.path = p;
		r.kind = name.substr(a + 1, b - a - 1);
		std::string when = name.substr(0, a);
		if (when.size() == 19) {
			when[10] = ' ';
			when[13] = ':';
			when[16] = ':';
		}
		r.when = when + " UTC";
		out.push_back(std::move(r));
	}
	std::sort(out.begin(), out.end(), [](const Report& x, const Report& y) { return x.path.filename() > y.path.filename(); });
	return out;
}

std::optional<Report> take_unseen(const char* kind) {
	const fs::path marker = crashes_dir() / ".last-seen";
	std::string seen = read_text_file(marker);
	while (!seen.empty() && (seen.back() == '\n' || seen.back() == '\r')) seen.pop_back();
	for (const Report& r : reports()) {
		if (r.kind != kind) continue;
		const std::string name = r.path.filename().string();
		if (name <= seen) return std::nullopt;
		files::write(marker, name + "\n");
		return r;
	}
	return std::nullopt;
}

std::string demangle_text(std::string_view text) {
#ifdef ED_HAS_CXXABI
	std::string out;
	out.reserve(text.size());
	size_t i = 0;
	while (i < text.size()) {
		const bool start = (i == 0 || text[i - 1] == ' ' || text[i - 1] == '(') && text.substr(i, 2) == "_Z";
		const bool start2 = (i == 0 || text[i - 1] == ' ' || text[i - 1] == '(') && text.substr(i, 3) == "__Z";
		if (start || start2) {
			size_t end = i;
			while (end < text.size() && (std::isalnum(static_cast<unsigned char>(text[end])) || text[end] == '_' || text[end] == '.' || text[end] == '$'))
				++end;
			const std::string symbol(text.substr(start2 ? i + 1 : i, end - (start2 ? i + 1 : i)));
			int status = 0;
			if (char* d = abi::__cxa_demangle(symbol.c_str(), nullptr, nullptr, &status)) {
				out += d;
				std::free(d);
				i = end;
				continue;
			}
		}
		out += text[i++];
	}
	return out;
#else
	return std::string(text);
#endif
}

std::string read_report(const fs::path& path) { return demangle_text(read_text_file(path)); }

std::string summary(std::string_view text) {
	const size_t at = text.find("What:");
	if (at == std::string_view::npos) return {};
	size_t start = at + 5;
	while (start < text.size() && text[start] == ' ') ++start;
	const size_t end = text.find('\n', start);
	return std::string(text.substr(start, end == std::string_view::npos ? std::string_view::npos : end - start));
}

// --- Help: Report a Problem… ---------------------------------------------------------------
fs::path downloads_dir() {
	std::error_code error;
	const fs::path downloads = files::home() / "Downloads";
	if (fs::is_directory(downloads, error)) return downloads;
	return files::home();
}

std::vector<std::pair<std::string, std::string>> bundle_entries() {
	std::vector<std::pair<std::string, std::string>> entries;
	const fs::path logs = files::config_dir() / "logs";
	std::string readme = std::format(
		"Odin problem report\n"
		"===================\n\n"
		"Version: odin-editor {} (commit {})\nOS: {}\nArch: {}\nGPU: {}\n\n"
		"What is in this zip: the editor's logs (odin.log, odin-server.log, daemon.log) and its latest crash reports.\n"
		"Home folder paths are written as ~, e-mail addresses and tokens (GitLab, GitHub, Anthropic...) are removed.\n"
		"No prompt, no file content, no session transcript, no minidump is included.\n"
		"Read it before you send it: it is plain text.\n",
		version(), commit(), g_state.os[0] ? g_state.os : os_description(), arch(), g_state.gpu[0] ? g_state.gpu : "(not known)");
	entries.emplace_back("README.txt", std::move(readme));
	const char* const kLogs[] = { "odin.log", "odin.log.1", "odin-server.log", "odin-server.log.1", "daemon.log", "daemon.log.old" };
	for (const char* name : kLogs) {
		std::string text;
		if (!files::read(logs / name, text)) continue;
		// the end of a big file is what matters
		if (text.size() > (1u << 20)) text = text.substr(text.size() - (1u << 20));
		entries.emplace_back(std::string("logs/") + name, scrub::all(text));
	}
	int count = 0;
	for (const Report& r : reports()) {
		if (++count > 5) break;
		entries.emplace_back("crashes/" + r.path.filename().string(), scrub::all(read_report(r.path)));
	}
	return entries;
}

uint32_t crc32(std::string_view data) {
	static const auto table = [] {
		std::array<uint32_t, 256> t{};
		for (uint32_t i = 0; i < 256; ++i) {
			uint32_t c = i;
			for (int k = 0; k < 8; ++k) c = (c & 1) ? 0xEDB88320u ^ (c >> 1) : c >> 1;
			t[i] = c;
		}
		return t;
	}();
	uint32_t crc = 0xFFFFFFFFu;
	for (unsigned char b : data) crc = table[(crc ^ b) & 0xFF] ^ (crc >> 8);
	return crc ^ 0xFFFFFFFFu;
}

std::string zip_store(const std::vector<std::pair<std::string, std::string>>& entries) {
	auto u16 = [](std::string& s, uint16_t v) {
		s += static_cast<char>(v & 0xFF);
		s += static_cast<char>(v >> 8);
	};
	auto u32 = [&](std::string& s, uint32_t v) {
		u16(s, static_cast<uint16_t>(v & 0xFFFF));
		u16(s, static_cast<uint16_t>(v >> 16));
	};
	const std::time_t now = std::time(nullptr);
	std::tm t{};
#ifdef _WIN32
	localtime_s(&t, &now);
#else
	localtime_r(&now, &t);
#endif
	const uint16_t dos_time = static_cast<uint16_t>((t.tm_hour << 11) | (t.tm_min << 5) | (t.tm_sec / 2));
	const uint16_t dos_date = static_cast<uint16_t>(((t.tm_year - 80) << 9) | ((t.tm_mon + 1) << 5) | t.tm_mday);
	std::string out, central;
	for (const auto& [name, data] : entries) {
		const uint32_t offset = static_cast<uint32_t>(out.size());
		const uint32_t crc = crc32(data);
		auto header = [&](std::string& s, bool is_central) {
			u32(s, is_central ? 0x02014b50u : 0x04034b50u);
			if (is_central) u16(s, 20); // made by
			u16(s, 20);                 // needed
			u16(s, 0x0800);             // UTF-8 names
			u16(s, 0);                  // stored
			u16(s, dos_time);
			u16(s, dos_date);
			u32(s, crc);
			u32(s, static_cast<uint32_t>(data.size()));
			u32(s, static_cast<uint32_t>(data.size()));
			u16(s, static_cast<uint16_t>(name.size()));
			u16(s, 0); // extra
			if (is_central) {
				u16(s, 0); // comment
				u16(s, 0); // disk
				u16(s, 0); // internal attributes
				u32(s, 0); // external attributes
				u32(s, offset);
			}
			s += name;
		};
		header(out, false);
		out += data;
		header(central, true);
	}
	const uint32_t central_offset = static_cast<uint32_t>(out.size());
	out += central;
	u32(out, 0x06054b50u);
	u16(out, 0);
	u16(out, 0);
	u16(out, static_cast<uint16_t>(entries.size()));
	u16(out, static_cast<uint16_t>(entries.size()));
	u32(out, static_cast<uint32_t>(central.size()));
	u32(out, central_offset);
	u16(out, 0);
	return out;
}

bool make_bundle(const fs::path& zip, std::string& error) {
	const std::string data = zip_store(bundle_entries());
	if (!files::write(zip, data)) {
		error = "cannot write " + scrub::paths(zip.string());
		return false;
	}
	return true;
}

// --- not fatal ----------------------------------------------------------------------------
void set_error_hook(ErrorHook hook) { g_error_hook.store(hook); }

void report_exception(std::string_view where, std::string_view what) {
	const std::string clean = scrub::all(what);
	log::error(std::format("{}: caught exception: {}", where, clean));
	log::breadcrumb("error", std::format("{}: {}", where, clean));
	static std::atomic<int> sent{ 0 };
	if (sent.fetch_add(1) >= 10) return;
	if (ErrorHook hook = g_error_hook.load()) hook(std::string(where).c_str(), clean.c_str());
}

std::string exception_text(const std::exception& e) {
	std::string type = typeid(e).name();
#ifdef ED_HAS_CXXABI
	int status = 0;
	if (char* d = abi::__cxa_demangle(type.c_str(), nullptr, nullptr, &status)) {
		type = d;
		std::free(d);
	}
#endif
	return type + ": " + e.what();
}

void guarded(std::string_view where, const std::function<void()>& fn) {
	if (!fn) return;
	try {
		fn();
	} catch (const std::exception& e) {
		report_exception(where, exception_text(e));
	} catch (...) {
		report_exception(where, "an exception of an unknown type");
	}
}

bool crash_test_allowed() {
	const char* allow = std::getenv("ODIN_ALLOW_CRASH_TEST");
	return allow && std::string_view(allow) == "1";
}

[[noreturn]] void crash_now(std::string_view how) {
	if (!crash_test_allowed()) {
		log::warn("a deliberate crash was asked without ODIN_ALLOW_CRASH_TEST=1: refused");
		std::fprintf(stderr, "odin: the crash test needs ODIN_ALLOW_CRASH_TEST=1\n");
		std::exit(2);
	}
	if (const char* quiet = std::getenv("ODIN_CRASH_TEST_QUIET"); quiet && std::string_view(quiet) == "1") g_quiet_exit.store(true);
	log::warn(std::format("deliberate crash ({}) requested", how));
	log::breadcrumb("debug", std::format("crash test {}", how));
	if (how == "abort") std::abort();
	if (how == "terminate") {
		std::thread([] { throw std::runtime_error("deliberate crash test (an uncaught exception)"); }).join();
	}
	volatile int* nowhere = nullptr;
	*nowhere = 42;
	std::abort();
}

// --- the UI thread not answering ---------------------------------------------------------
namespace {

std::atomic<int64_t> g_beat_ms{ 0 };
std::atomic<int> g_ui_waits{ 0 };
std::atomic<bool> g_watch_stop{ false };
std::atomic<bool> g_watching{ false };
unsigned g_ui_number = 0;
char g_hang_detail[160];

int64_t mono_ms() {
	return std::chrono::duration_cast<std::chrono::milliseconds>(std::chrono::steady_clock::now().time_since_epoch()).count();
}

#if defined(_WIN32) && (defined(_M_X64) || defined(__x86_64__))
HANDLE g_ui_thread = nullptr;
uint64_t g_ui_stack_low = 0, g_ui_stack_high = 0;
unsigned char g_stack_copy[512 * 1024];

void remember_ui_thread() {
	DuplicateHandle(GetCurrentProcess(), GetCurrentThread(), GetCurrentProcess(), &g_ui_thread,
		THREAD_SUSPEND_RESUME | THREAD_GET_CONTEXT | THREAD_QUERY_INFORMATION, FALSE, 0);
	const NT_TIB* tib = reinterpret_cast<const NT_TIB*>(NtCurrentTeb());
	g_ui_stack_low = reinterpret_cast<uint64_t>(tib->StackLimit);
	g_ui_stack_high = reinterpret_cast<uint64_t>(tib->StackBase);
}

// The thread is suspended only to copy its registers and its stack (no lock is taken while it is:
// the unwinder's lookups could wait on one it holds); the copy is unwound after it runs again.
int capture_ui(uint64_t* pcs, int max) {
	if (!g_ui_thread) return 0;
	CONTEXT ctx{};
	ctx.ContextFlags = CONTEXT_FULL;
	if (SuspendThread(g_ui_thread) == static_cast<DWORD>(-1)) return 0;
	uint64_t rsp = 0;
	size_t size = 0;
	if (GetThreadContext(g_ui_thread, &ctx)) {
		rsp = ctx.Rsp;
		if (rsp >= g_ui_stack_low && rsp < g_ui_stack_high) {
			size = std::min<size_t>(static_cast<size_t>(g_ui_stack_high - rsp), sizeof(g_stack_copy));
			std::memcpy(g_stack_copy, reinterpret_cast<const void*>(rsp), size);
		}
	}
	ResumeThread(g_ui_thread);
	if (size == 0) return 0;
	const uint64_t lo = reinterpret_cast<uint64_t>(g_stack_copy), hi = lo + size;
	auto rebase = [&](uint64_t v) { return v >= rsp && v < rsp + size ? v - rsp + lo : v; };
	for (size_t at = 0; at + 8 <= size; at += 8) {
		uint64_t v;
		std::memcpy(&v, g_stack_copy + at, 8);
		const uint64_t r = rebase(v);
		if (r != v) std::memcpy(g_stack_copy + at, &r, 8);
	}
	ctx.Rsp = rebase(ctx.Rsp);
	ctx.Rbp = rebase(ctx.Rbp);
	ctx.Rbx = rebase(ctx.Rbx);
	ctx.Rsi = rebase(ctx.Rsi);
	ctx.Rdi = rebase(ctx.Rdi);
	ctx.R12 = rebase(ctx.R12);
	ctx.R13 = rebase(ctx.R13);
	ctx.R14 = rebase(ctx.R14);
	ctx.R15 = rebase(ctx.R15);
	int n = 0;
	while (n < max) {
		pcs[n++] = ctx.Rip;
		DWORD64 image = 0;
		PRUNTIME_FUNCTION entry = RtlLookupFunctionEntry(ctx.Rip, &image, nullptr);
		if (!entry) {
			// a leaf: its return address on top of the stack
			if (ctx.Rsp < lo || ctx.Rsp + 8 > hi) break;
			std::memcpy(&ctx.Rip, reinterpret_cast<const void*>(ctx.Rsp), 8);
			ctx.Rsp += 8;
		} else {
			PVOID handler_data = nullptr;
			DWORD64 establisher = 0;
			RtlVirtualUnwind(UNW_FLAG_NHANDLER, image, ctx.Rip, entry, &ctx, &handler_data, &establisher, nullptr);
		}
		if (ctx.Rip == 0 || ctx.Rsp < lo || ctx.Rsp >= hi) break;
	}
	return n;
}
#elif defined(__APPLE__)
mach_port_t g_ui_port = MACH_PORT_NULL;
uintptr_t g_ui_stack_low = 0, g_ui_stack_high = 0;

void remember_ui_thread() {
	pthread_t self = pthread_self();
	g_ui_port = pthread_mach_thread_np(self);
	g_ui_stack_high = reinterpret_cast<uintptr_t>(pthread_get_stackaddr_np(self));
	g_ui_stack_low = g_ui_stack_high - pthread_get_stacksize_np(self);
}

// suspended while its frame-pointer chain is read (plain loads of its stack: no lock is taken)
int capture_ui(uint64_t* pcs, int max) {
	if (g_ui_port == MACH_PORT_NULL || thread_suspend(g_ui_port) != KERN_SUCCESS) return 0;
	int n = 0;
	uintptr_t fp = 0;
#if defined(__arm64__) || defined(__aarch64__)
	arm_thread_state64_t st{};
	mach_msg_type_number_t count = ARM_THREAD_STATE64_COUNT;
	if (thread_get_state(g_ui_port, ARM_THREAD_STATE64, reinterpret_cast<thread_state_t>(&st), &count) == KERN_SUCCESS) {
		pcs[n++] = arm_thread_state64_get_pc(st);
		if (n < max) pcs[n++] = arm_thread_state64_get_lr(st); // the caller of a leaf (a trap)
		fp = arm_thread_state64_get_fp(st);
	}
#else
	x86_thread_state64_t st{};
	mach_msg_type_number_t count = x86_THREAD_STATE64_COUNT;
	if (thread_get_state(g_ui_port, x86_THREAD_STATE64, reinterpret_cast<thread_state_t>(&st), &count) == KERN_SUCCESS) {
		pcs[n++] = st.__rip;
		fp = st.__rbp;
	}
#endif
	while (n < max && fp >= g_ui_stack_low && fp + 16 <= g_ui_stack_high && (fp & 7) == 0) {
		const uintptr_t next = reinterpret_cast<const uintptr_t*>(fp)[0];
		const uintptr_t ret = reinterpret_cast<const uintptr_t*>(fp)[1];
		if (ret == 0) break;
		pcs[n++] = ret;
		if (next <= fp) break;
		fp = next;
	}
	thread_resume(g_ui_port);
	return n;
}
#elif !defined(_WIN32)
pthread_t g_ui_pthread{};
std::atomic<int> g_signal_frames{ -1 };
void* g_signal_pcs[64];
int g_capture_signal = 0;

void on_capture_signal(int) {
	const int saved = errno;
	g_signal_frames.store(backtrace(g_signal_pcs, 64));
	errno = saved;
}

void remember_ui_thread() {
	g_ui_pthread = pthread_self();
	g_capture_signal = SIGRTMIN + 5;
	void* warm[2];
	backtrace(warm, 2); // loads what backtrace() needs before a handler calls it
	struct sigaction sa{};
	sa.sa_handler = &on_capture_signal;
	sigemptyset(&sa.sa_mask);
	sa.sa_flags = SA_RESTART;
	sigaction(g_capture_signal, &sa, nullptr);
}

// the thread records its own stack in a signal handler
int capture_ui(uint64_t* pcs, int max) {
	if (!g_capture_signal) return 0;
	g_signal_frames.store(-1);
	if (pthread_kill(g_ui_pthread, g_capture_signal) != 0) return 0;
	for (int i = 0; i < 100 && g_signal_frames.load() < 0; ++i) std::this_thread::sleep_for(std::chrono::milliseconds(10));
	const int got = g_signal_frames.load();
	int n = 0;
	for (int i = 2; i < got && n < max; ++i) pcs[n++] = reinterpret_cast<uint64_t>(g_signal_pcs[i]); // the handler's own frames skipped
	return n;
}
#else
void remember_ui_thread() {}
int capture_ui(uint64_t*, int) { return 0; }
#endif

// the report: header, the UI thread's stack, the tail (breadcrumbs, the log's last lines)
fs::path write_hang_report(int64_t stalled_ms) {
	uint64_t pcs[64];
	const int n = capture_ui(pcs, 64);
	Fault fault = fault_now("not responding", "");
	fault.thread = g_ui_number;
	std::snprintf(g_hang_detail, sizeof(g_hang_detail), "the UI thread has not answered for %lld s", static_cast<long long>(stalled_ms / 1000));
	fault.detail = g_hang_detail;
	char name[128];
	report_name(name, sizeof(name), fault.unix_seconds, "hang", fault.pid);
	auto body = [&](Writer& out) {
		write_header(out, fault);
		out.str("\nUI thread stack\n---------------\n");
		if (n == 0) out.str("(could not be read)\n");
#ifdef _WIN32
		sym_init();
#endif
		for (int i = 0; i < n; ++i) {
			Frame f;
#ifdef _WIN32
			resolve(pcs[i], i, f);
#else
			resolve(reinterpret_cast<void*>(pcs[i]), f);
#endif
			write_frame(out, i, f);
		}
		write_tail(out);
	};
#ifdef _WIN32
	const HANDLE file = create_in_dir(name, L"");
	if (file == INVALID_HANDLE_VALUE) return {};
	{
		Writer out(sink_handle, file);
		body(out);
	}
	CloseHandle(file);
#else
	const int fd = create_in_dir(name);
	if (fd < 0) return {};
	{
		Writer out(sink_fd, reinterpret_cast<void*>(static_cast<intptr_t>(fd)));
		body(out);
	}
	::close(fd);
#endif
	return crashes_dir() / name;
}

} // namespace

void ui_beat() { g_beat_ms.store(mono_ms()); }

UiWait::UiWait() { g_ui_waits.fetch_add(1); }
UiWait::~UiWait() {
	ui_beat();
	g_ui_waits.fetch_sub(1);
}

void watch_ui(double seconds, std::function<void(const fs::path&)> on_hang) {
	if (g_watching.exchange(true)) return;
	remember_ui_thread();
	g_ui_number = log::thread_number();
	ui_beat();
	g_watch_stop.store(false);
	const int64_t limit = static_cast<int64_t>(seconds * 1000.0);
	// detached: an early return of the app never leaves a joinable thread behind; stop_watch_ui()
	// tells it to end
	std::thread([limit, on_hang] {
		bool reported = false;
		int64_t last = mono_ms();
		while (!g_watch_stop.load()) {
			std::this_thread::sleep_for(std::chrono::milliseconds(250));
			const int64_t now = mono_ms();
			// the watchdog itself stood still (the machine slept): not the UI's stall
			if (now - last > 3000 || g_ui_waits.load() > 0) ui_beat();
			last = now;
			const int64_t stalled = now - g_beat_ms.load();
			if (stalled < limit) {
				reported = false;
				continue;
			}
			if (reported) continue;
			reported = true;
			log::write(log::Level::Error, std::format("the UI thread has not answered for {} s: its stack goes to a hang report", stalled / 1000));
			const fs::path report = write_hang_report(stalled);
			if (!report.empty() && on_hang && !g_watch_stop.load()) on_hang(report);
		}
	}).detach();
}

void stop_watch_ui() {
	g_watch_stop.store(true);
}

} // namespace ed::crash
