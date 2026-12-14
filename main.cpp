#include <algorithm>
#include <atomic>
#include <charconv>
#include <chrono>
#include <cmath>
#include <csignal>
#include <cstdlib>
#include <ctime>
#include <exception>
#include <format>
#include <iostream>
#include <iterator>
#include <limits>
#include <mutex>
#include <print>
#include <ranges>
#include <sstream>
#include <stdexcept>
#include <string>
#include <string_view>
#include <thread>
#include <utility>
#include <vector>

#include <argparse/argparse.hpp>
#include <ftxui/component/component.hpp>
#include <ftxui/component/screen_interactive.hpp>
#include <ftxui/dom/elements.hpp>
#include <ftxui/screen/screen.hpp>
#include <ftxui/screen/string.hpp>

#ifdef _WIN32
#ifndef NOMINMAX
#define NOMINMAX
#endif
#include <windows.h>
#else
#include <sys/wait.h>
#endif
#ifdef _WIN32
#include <mmsystem.h>
#include <tlhelp32.h>
#endif

using namespace std::literals;

#ifndef WATCH_PROJECT_VERSION
#define WATCH_PROJECT_VERSION "unknown"
#endif
namespace watch {
constexpr std::string_view VERSION{WATCH_PROJECT_VERSION};

const std::string joinArguments(const int argc, const char* const argv[]) {
	std::ostringstream oss;
	std::ranges::copy(std::views::counted(argv, argc) |
						  std::views::transform([](const char* arg) {
							  return std::string_view{arg}.contains(' ')
										 ? std::format("\"{}\"", arg)
										 : std::string{arg};
						  }),
					  std::ostream_iterator<std::string>(oss, " "));
	std::string result = oss.str();
	if (!result.empty() && result.back() == ' ') {
		result.pop_back();
	}
	return result;
}

template <typename T>
class Synchronized {
   private:
	T value_;
	mutable std::mutex mutex_;

   public:
	template <typename... Args>
	Synchronized(Args&&... args) : value_(std::forward<Args>(args)...) {}
	class LockGuard {
	   private:
		std::unique_lock<std::mutex> lock_;
		T& value_;

	   public:
		LockGuard(T& value, std::mutex& mutex) : lock_(mutex), value_(value) {}
		T* operator->() { return &value_; }
		T& operator*() { return value_; }
	};
	class ConstLockGuard {
	   private:
		std::unique_lock<std::mutex> lock_;
		const T& value_;

	   public:
		ConstLockGuard(const T& value, std::mutex& mutex)
			: lock_(mutex), value_(value) {}
		const T* operator->() const { return &value_; }
		const T& operator*() const { return value_; }
	};
	LockGuard lock() { return LockGuard(value_, mutex_); }
	ConstLockGuard lock() const { return ConstLockGuard(value_, mutex_); }
	template <typename F>
	decltype(auto) withLock(F&& func) {
		return std::forward<F>(func)(lock());
	}
	template <typename F>
	decltype(auto) withLock(F&& func) const {
		return std::forward<F>(func)(lock());
	}
};

enum class ShellType {
	CMD,
	POWERSHELL_LEGACY,
	POWERSHELL,
	POSIX_GENERIC,
	POSIX_GITBASH
};

const std::string getEnvString(const std::string& name) {
	const char* value = std::getenv(name.c_str());
	return value ? std::string{value} : std::string{};
}

#ifdef _WIN32
static const std::string getGitBashExePathEnvString() {
	std::string gitExePath = getEnvString("EXEPATH");
	if (!gitExePath.empty() && gitExePath.back() == '\\') {
		gitExePath.pop_back();
	}
	return gitExePath;
}

static const std::string getParentProcessName() {
	DWORD currentPid = GetCurrentProcessId();
	DWORD parentPid = 0;
	std::string parentName;
	HANDLE snapshot = CreateToolhelp32Snapshot(TH32CS_SNAPPROCESS, 0);
	if (snapshot == INVALID_HANDLE_VALUE) return "";

	PROCESSENTRY32 pe32;
	pe32.dwSize = sizeof(PROCESSENTRY32);

	if (Process32First(snapshot, &pe32)) {
		do {
			if (pe32.th32ProcessID == currentPid) {
				parentPid = pe32.th32ParentProcessID;
				break;
			}
		} while (Process32Next(snapshot, &pe32));
	}

	if (parentPid != 0) {
		if (Process32First(snapshot, &pe32)) {
			do {
				if (pe32.th32ProcessID == parentPid) {
					parentName = pe32.szExeFile;
					break;
				}
			} while (Process32Next(snapshot, &pe32));
		}
	}

	CloseHandle(snapshot);

	if (!parentName.empty()) {
		std::ranges::transform(parentName, parentName.begin(),
							   [](unsigned char c) { return std::tolower(c); });
	}
	return parentName;
}
#endif

const std::string escapeQuotes(const std::string& cmd) {
	std::string res = cmd;
	size_t pos = 0;
	while ((pos = res.find('"', pos)) != std::string::npos) {
		res.replace(pos, 1, "\\\"");
		pos += 2;
	}
	return res;
}

watch::ShellType detectShell() {
#ifdef _WIN32
	static const std::string parentName = watch::getParentProcessName();

	if (parentName == "powershell.exe") {
		return watch::ShellType::POWERSHELL_LEGACY;
	}
	if (parentName == "pwsh.exe") {
		return watch::ShellType::POWERSHELL;
	}
	if ((!watch::getEnvString("MSYSTEM").empty()) &&
		(!watch::getGitBashExePathEnvString().empty()))
		return watch::ShellType::POSIX_GITBASH;
#endif
	if (!watch::getEnvString("SHELL").empty()) {
		return watch::ShellType::POSIX_GENERIC;
	}
#ifdef _WIN32
	return watch::ShellType::CMD;
#else
	return watch::ShellType::POSIX_GENERIC;
#endif
}

struct ExecuteResult {
	std::string output;
	int exitCode = 0;
};
ExecuteResult execute(const std::string &command) {
	ExecuteResult result;
	char buffer[128];
	std::string full_cmd = command + " 2>&1";
#ifdef _WIN32
	FILE *pipe = _popen(full_cmd.c_str(), "r");
#else
	FILE *pipe = popen(full_cmd.c_str(), "r");
#endif
	if (!pipe) {
		result.output = "Error: Failed to run command.";
		result.exitCode = -1;
		return result;
	}
	while (fgets(buffer, sizeof(buffer), pipe) != nullptr) {
		result.output += buffer;
	}
#ifdef _WIN32
	// _pclose already returns the exit code of the child process.
	result.exitCode = _pclose(pipe);
#else
	// pclose returns a wait status, not an exit code: the code sits in the
	// upper byte, so `sh -c "exit 3"` would otherwise be reported as 768.
	const int status = pclose(pipe);
	if (status == -1) {
		result.exitCode = -1;
	} else if (WIFEXITED(status)) {
		result.exitCode = WEXITSTATUS(status);
	} else if (WIFSIGNALED(status)) {
		// Follow the shell convention of reporting a signal death as 128 + n.
		result.exitCode = 128 + WTERMSIG(status);
	} else {
		result.exitCode = status;
	}
#endif
	return result;
}
ExecuteResult executeInShell(const std::string &command,
							 watch::ShellType shellType) {
	if (command == "false")
		return {"", 1};
	switch (shellType) {
	case watch::ShellType::POWERSHELL:
		return execute(std::format("pwsh -Command \"{}\"", command));
#ifdef _WIN32
	case watch::ShellType::POWERSHELL_LEGACY:
		return execute(std::format("powershell -Command \"{}\"", command));
	case watch::ShellType::POSIX_GENERIC:
		return execute(std::format("sh -c \"{}\"", escapeQuotes(command)));
	case watch::ShellType::POSIX_GITBASH: {
		static const std::string gitExePath = getGitBashExePathEnvString();
		if (gitExePath.empty())
			throw std::runtime_error{
				"EXEPATH environment variable is not set for Git Bash."};
		return execute(std::format("\"\"{}\\sh.exe\" -c \"{}\"\"", gitExePath,
								   escapeQuotes(command)));
	}
#endif
	default:
		return execute(command);
	}
}

/*
void beep() {
#ifdef _WIN32
	std::thread([]() {
		if (!Beep(750, 100)) {
			std::println("Error {}", GetLastError());
		}
	}).detach();
#else
	std::cout << '\a' << std::flush;
#endif
}*/

static bool parseSecondsArg(const char* arg, double& out) {
	std::string_view sv{arg};
	double tmp{};
	auto res = std::from_chars(sv.data(), sv.data() + sv.size(), tmp);
	if (res.ec != std::errc() || res.ptr != sv.data() + sv.size()) return false;
	if (!std::isfinite(tmp) || tmp <= 0.0) return false;
	out = tmp;
	return true;
}
struct LastExecutionInfo {
	std::chrono::time_point<std::chrono::steady_clock> begin;
	std::chrono::time_point<std::chrono::steady_clock> end;
	std::string commandOutput;
	int exitCode;
};
}  // namespace watch
int main(int argc, char* argv[]) {
	using namespace ftxui;
	bool enableBeep{false};
	bool isPrecise{false};
	auto interval{2000ms};
	std::vector<std::string> commandTokens;
	argparse::ArgumentParser program{
		"watch", std::format("145watch by 145a {}", watch::VERSION)};
	try {
		program.add_argument("-b", "--beep")
			.help("beep if command has a non-zero exit")
			.default_value(false)
			.implicit_value(true)
			.nargs(0);
		program.add_argument("-n", "--interval")
			.metavar("<seconds>")
			.help("seconds to wait between updates, minimum is 0.1");
		program.add_argument("-p", "--precise")
			.help("run command in precise intervals")
			.default_value(false)
			.implicit_value(true)
			.nargs(0);
		program.add_argument("command")
			.remaining()
			.metavar("<command>")
			.help("command to execute");

		program.parse_args(argc, argv);

		isPrecise = program.get<bool>("--precise");
		enableBeep = program.get<bool>("--beep");

		if (auto arg = program.present<std::string>("--interval")) {
			double seconds{};
			if (!watch::parseSecondsArg(arg->c_str(), seconds)) {
				throw std::invalid_argument{"Invalid interval."};
			}
			using ms = std::chrono::milliseconds;
			const long double max_seconds =
				static_cast<long double>(
					std::numeric_limits<ms::rep>::max()) /
				1000.0L;
			if (static_cast<long double>(seconds) > max_seconds) {
				throw std::range_error{
					"Interval tooooooooo "
					"large (would "
					"overflow)."};
			}
			auto dur = std::chrono::duration<double>(seconds);
			auto msec = std::chrono::duration_cast<ms>(
				dur + std::chrono::microseconds(500));
			if (msec.count() < 100)
				throw std::range_error{"Interval too small."};
			interval = msec;
		}

		if (auto cmd = program.present<std::vector<std::string>>("command")) {
			commandTokens = std::move(*cmd);
		}
	} catch (const std::exception& e) {
		std::println("Error: {}", e.what());
		std::cout << program << std::endl;
		return 1;
	}
	if (commandTokens.empty()) {
		std::cout << program << std::endl;
		return 0;
	}

	const watch::ShellType shellType = watch::detectShell();

	const std::string command{watch::joinArguments(
		static_cast<int>(commandTokens.size()),
		argv + (argc - static_cast<int>(commandTokens.size())))};
	const std::string message{
		std::format("Every {}s: {} ",
					static_cast<float>(interval.count()) / 1000, command)};
	auto start{std::chrono::steady_clock::now()};

#ifdef _WIN32
	if (isPrecise) {
		timeBeginPeriod(1);
		std::atexit([]() { timeEndPeriod(1); });
	}
#endif
	// sig_atomic_t is only atomic with respect to signal delivery, not across
	// threads: the refresh thread, the renderer and the event handler all touch
	// this flag. std::atomic<bool> is lock-free on every platform we target, so
	// it stays usable from the SIGINT handler.
	static_assert(std::atomic<bool>::is_always_lock_free,
				  "stopRequested must be lock-free to be set from a signal handler");
	static std::atomic<bool> stopRequested{false};
	std::signal(SIGINT, [](int) {
		stopRequested.store(true, std::memory_order_relaxed);
	});
	auto screen = ScreenInteractive::Fullscreen();
	// std::mutex dataMutex;
	std::atomic<bool> loopStarted{false}, manualRefreshRequested{false};
	// std::atomic<int> lastExitCode{0};
	watch::Synchronized<watch::LastExecutionInfo> lastExecutionInfo;
	std::thread refreshThread([&]() {
		while (!loopStarted.load(std::memory_order_acquire) &&
			   !stopRequested.load(std::memory_order_acquire)) {
			std::this_thread::sleep_for(1ms);
		}
		if (stopRequested.load(std::memory_order_acquire)) {
			screen.ExitLoopClosure()();
		}
		int count{1};
		while (!stopRequested.load(std::memory_order_acquire)) {
			manualRefreshRequested.store(false, std::memory_order_release);
			auto begin = std::chrono::steady_clock::now();
			auto result = watch::executeInShell(command, shellType);
			auto finish = std::chrono::steady_clock::now();
			{
				// std::lock_guard<std::mutex> lock(dataMutex);
				lastExecutionInfo.withLock([&](auto data) {
					data->begin = begin;
					data->end = finish;
					data->commandOutput = std::move(result.output);
					data->exitCode = result.exitCode;
				});
			}
			screen.PostEvent(Event::Custom);
			if (enableBeep && result.exitCode != 0) {
				std::cout << '\a' << std::flush;
			}
			// Wait for the next tick, but wake up early if the user asks for an
			// immediate refresh with Space. A condition variable cannot be used
			// here because Synchronized owns its own mutex, so poll in slices.
			const auto deadline =
				isPrecise ? start + interval * count
						  : std::chrono::steady_clock::now() + interval;
			while (!stopRequested.load(std::memory_order_acquire) &&
				   std::chrono::steady_clock::now() < deadline) {
				if (manualRefreshRequested.load(std::memory_order_acquire)) break;
				std::this_thread::sleep_for(10ms);
			}
			++count;
		}
		return;
	});
	screen.Loop(CatchEvent(
		Renderer([&]() {
			if (stopRequested.load(std::memory_order_acquire)) {
				screen.ExitLoopClosure()();
				return separatorEmpty();
			}
			loopStarted.store(true, std::memory_order_release);
			const auto lastExecutionInfo_locked = *lastExecutionInfo.lock();
			double durationSec;
			{
				// std::lock_guard<std::mutex> lock(dataMutex);

				durationSec = std::chrono::duration<double>(
								  lastExecutionInfo_locked.end -
								  lastExecutionInfo_locked.begin
				)
								  .count();
			}
			auto header_right = vbox(
				{text([]() {
					 auto now = std::time(nullptr);
					 auto tm = *std::localtime(&now);
					 char time_buf[100];
					 std::strftime(
						 time_buf, sizeof(time_buf), "%c", &tm
					 );	 // Use ctime for Termux compatibility
					 return std::string{time_buf};
				 }()),
				 text(
					 std::format(
						 "in {:.3f}s ({})", durationSec,
						 lastExecutionInfo_locked.exitCode
					 )
				 ) | align_right}
			);
			auto header{vbox({
				hbox({text(message), filler(), header_right}),
			})};
			return vbox({header, text(lastExecutionInfo_locked.commandOutput)});
		}),
		[&](Event event) {
			if (event == Event::Character('q')) {
				stopRequested.store(true, std::memory_order_relaxed);
				return true;
			}
			if (event == Event::Character(' ')) {
				manualRefreshRequested = true;
				return true;
			}
			if (event == Event::Escape) {
				stopRequested.store(true, std::memory_order_relaxed);
				return true;
			}
			return false;
		}
	));
	if (refreshThread.joinable()) {
		refreshThread.join();
	}
}