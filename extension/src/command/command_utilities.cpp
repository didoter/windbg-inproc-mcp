#include "pch.h"
#include "command/command_utilities.h"
#include "utils/output_callbacks.h"
#include "utils/logger.h"
#include <atlcomcli.h>
#include <algorithm>
#include <atomic>
#include <chrono>
#include <future>
#include <iomanip>
#include <mutex>
#include <random>
#include <sstream>
#include <thread>

std::mutex CommandUtilities::s_staticMembersMutex;
static std::mutex s_executeMutex;
static std::atomic<bool> s_engineOrphaned{false};

std::string CommandUtilities::g_sessionId;
double CommandUtilities::g_lastExecutionTime = 0.0;

namespace {

enum class TimeoutCategory {
    Quick,
    Normal,
    Slow,
    Analysis,
    Bulk
};

static void TryInterruptDebugger(IDebugControl* control) {
    if (control) {
        control->SetInterrupt(DEBUG_INTERRUPT_ACTIVE);
    }
    CComPtr<IDebugClient> client;
    if (SUCCEEDED(DebugCreate(__uuidof(IDebugClient), (void**)&client))) {
        CComQIPtr<IDebugControl> ctrl(client);
        if (ctrl) {
            ctrl->SetInterrupt(DEBUG_INTERRUPT_ACTIVE);
        }
    }
}

static TimeoutCategory CategorizeCommand(const std::string& command) {
    std::string lowerCommand = command;
    std::transform(lowerCommand.begin(), lowerCommand.end(), lowerCommand.begin(),
        [](char c) { return static_cast<char>(std::tolower(static_cast<unsigned char>(c))); });

    if (lowerCommand.find("version") == 0 ||
        lowerCommand.find("r") == 0 ||
        lowerCommand.find("k") == 0 ||
        lowerCommand.find("u") == 0 ||
        lowerCommand.find("db") == 0 ||
        lowerCommand.find("dd") == 0 ||
        lowerCommand.find("dw") == 0 ||
        lowerCommand.find("dq") == 0) {
        return TimeoutCategory::Quick;
    }

    if (lowerCommand.find("!analyze") == 0 ||
        lowerCommand.find("!pool") == 0 ||
        lowerCommand.find("!heap") == 0 ||
        lowerCommand.find("!handle") == 0 ||
        lowerCommand.find("!search") == 0) {
        return TimeoutCategory::Analysis;
    }

    if (lowerCommand.find("!for_each") == 0 ||
        lowerCommand.find("lm") == 0 ||
        lowerCommand.find("!process 0 0") == 0) {
        return TimeoutCategory::Bulk;
    }

    if (lowerCommand.find("!process") == 0 ||
        lowerCommand.find("!thread") == 0 ||
        lowerCommand.find("!dlls") == 0 ||
        lowerCommand.find("!address") == 0) {
        return TimeoutCategory::Slow;
    }

    return TimeoutCategory::Normal;
}

static unsigned int GetTimeoutForCategory(TimeoutCategory category) {
    switch (category) {
        case TimeoutCategory::Quick: return Constants::QUICK_TIMEOUT_MS;
        case TimeoutCategory::Normal: return Constants::NORMAL_TIMEOUT_MS;
        case TimeoutCategory::Slow: return Constants::SLOW_TIMEOUT_MS;
        case TimeoutCategory::Analysis: return Constants::ANALYSIS_TIMEOUT_MS;
        case TimeoutCategory::Bulk: return Constants::BULK_TIMEOUT_MS;
        default: return Constants::NORMAL_TIMEOUT_MS;
    }
}

class CommandExecutor {
public:
    struct CommandResult {
        std::string output;
        HRESULT hr;
        bool hasTimedOut;

        CommandResult() : output(""), hr(S_OK), hasTimedOut(false) {}
        CommandResult(const std::string& out, HRESULT result = S_OK, bool timedOut = false)
            : output(out), hr(result), hasTimedOut(timedOut) {}
    };

    struct ExecutionState {
        std::promise<CommandResult> promise;
        std::atomic<bool> completed{false};
        std::atomic<bool> abandoned{false};

        void finish(const CommandResult& r) {
            if (abandoned.load(std::memory_order_acquire)) {
                return;
            }
            bool expected = false;
            if (!completed.compare_exchange_strong(expected, true, std::memory_order_acq_rel)) {
                return;
            }
            try {
                promise.set_value(r);
            } catch (const std::future_error&) {
                MCP_LOG_WARN("ExecutionState: promise already completed");
            }
            s_engineOrphaned.store(false);
        }

        void abandon() {
            abandoned.store(true, std::memory_order_release);
            bool expected = false;
            if (!completed.compare_exchange_strong(expected, true, std::memory_order_acq_rel)) {
                return;
            }
            try {
                promise.set_value(CommandResult("", E_ABORT, true));
            } catch (const std::future_error&) {
            }
        }
    };

    static CommandResult ExecuteWithTimeout(const std::string& command, unsigned int timeoutMs) {
        std::lock_guard<std::mutex> execLock(s_executeMutex);

        if (s_engineOrphaned.load()) {
            MCP_LOG_WARN(std::string("ExecuteWinDbgCommand rejected (engine busy), call break_debugger: ")
                + McpLog::Truncate(command, 120));
            return CommandResult(
                "Debugger engine busy: previous command did not finish. "
                "Call break_debugger (MCP tool) or .break in WinDbg, wait for it to complete, then retry.",
                E_ABORT);
        }

        CommandResult result;
        auto state = std::make_shared<ExecutionState>();
        auto future = state->promise.get_future();
        auto sharedControl = std::make_shared<CComQIPtr<IDebugControl>>();

        std::thread executionThread([state, command, sharedControl]() {
            CommandResult cmdResult("Internal error: command did not produce a result", E_FAIL);
            CComPtr<IDebugClient> client;
            try {
                HRESULT hr = DebugCreate(__uuidof(IDebugClient), (void**)&client);
                if (FAILED(hr)) {
                    cmdResult = CommandResult("Failed to create debug client", hr);
                } else {
                    CComQIPtr<IDebugControl> control(client);
                    if (!control) {
                        cmdResult = CommandResult("Failed to get debug control interface", E_FAIL);
                    } else {
                        *sharedControl = control;

                        CComPtr<OutputCallbacks> callbacks;
                        callbacks = new OutputCallbacks();

                        hr = client->SetOutputCallbacks(callbacks);
                        if (FAILED(hr)) {
                            cmdResult = CommandResult("Failed to set output callbacks", hr);
                        } else {
                            hr = control->Execute(DEBUG_OUTCTL_THIS_CLIENT, command.c_str(), DEBUG_EXECUTE_DEFAULT);
                            std::string output = callbacks->GetOutput();
                            client->SetOutputCallbacks(nullptr);
                            cmdResult = CommandResult(output, hr);
                        }
                    }
                }
            } catch (const std::exception& e) {
                cmdResult = CommandResult(std::string("Exception: ") + e.what(), E_FAIL);
            } catch (...) {
                cmdResult = CommandResult("Unknown exception", E_FAIL);
            }

            if (client) {
                try {
                    client->SetOutputCallbacks(nullptr);
                } catch (...) {
                }
            }
            state->finish(cmdResult);
        });

        auto status = future.wait_for(std::chrono::milliseconds(timeoutMs));

        if (status == std::future_status::timeout) {
            MCP_LOG_WARN(std::string("Command timeout, interrupting: ") + McpLog::Truncate(command, 200));

            for (int attempt = 0; attempt < 20; ++attempt) {
                TryInterruptDebugger(*sharedControl);
                auto interruptStatus = future.wait_for(std::chrono::milliseconds(500));
                if (interruptStatus == std::future_status::ready) {
                    result = future.get();
                    result.hasTimedOut = true;
                    if (executionThread.joinable()) {
                        executionThread.join();
                    }
                    MCP_LOG_INFO("Command finished after interrupt");
                    return result;
                }
            }

            MCP_LOG_ERROR(std::string("Command orphaned (still running): ") + McpLog::Truncate(command, 200)
                + " — subsequent commands need break_debugger or .break");
            s_engineOrphaned.store(true);
            result.hasTimedOut = true;
            result.hr = E_ABORT;
            result.output = "Command timed out after " + std::to_string(timeoutMs) +
                " ms and could not be interrupted. Debugger may still be busy; run .break in WinDbg before retrying.";

            state->abandon();
            if (executionThread.joinable()) {
                executionThread.detach();
            }
            return result;
        }

        result = future.get();
        if (executionThread.joinable()) {
            executionThread.join();
        }
        return result;
    }
};

} // namespace

std::string CommandUtilities::ExecuteWinDbgCommand(const std::string& command, unsigned int timeoutMs) {
    if (command.empty()) {
        throw std::invalid_argument("Command cannot be empty");
    }

    MCP_LOG_INFO(std::string("ExecuteWinDbgCommand start: ") + McpLog::Truncate(command, 200)
        + " timeout_ms=" + std::to_string(timeoutMs));

    const auto start = std::chrono::steady_clock::now();

    try {
        auto result = CommandExecutor::ExecuteWithTimeout(command, timeoutMs);

        const auto elapsed = std::chrono::duration<double>(
            std::chrono::steady_clock::now() - start).count();
        {
            std::lock_guard<std::mutex> lock(s_staticMembersMutex);
            g_lastExecutionTime = elapsed;
        }

        if (result.hasTimedOut) {
            MCP_LOG_WARN(std::string("ExecuteWinDbgCommand timeout: ") + McpLog::Truncate(command, 200));
            throw std::runtime_error("Command timed out after " + std::to_string(timeoutMs) + " ms");
        }

        if (FAILED(result.hr)) {
            std::ostringstream oss;
            oss << "Command failed with HRESULT: 0x" << std::hex << result.hr;
            if (!result.output.empty()) {
                oss << " - " << result.output;
            }
            throw std::runtime_error(oss.str());
        }

        return result.output;
    } catch (const std::exception& e) {
        throw std::runtime_error(std::string("Command execution failed: ") + e.what());
    }
}

std::string CommandUtilities::BreakDebugger() {
    const bool wasOrphaned = s_engineOrphaned.load();
    MCP_LOG_INFO(std::string("BreakDebugger: begin engine_orphaned=") + (wasOrphaned ? "true" : "false"));

    {
        std::lock_guard<std::mutex> lock(s_executeMutex);
        for (int i = 0; i < 10; ++i) {
            TryInterruptDebugger(nullptr);
            std::this_thread::sleep_for(std::chrono::milliseconds(100));
        }
        MCP_LOG_INFO("BreakDebugger: SetInterrupt x10 completed");
        if (s_engineOrphaned.load()) {
            MCP_LOG_INFO("BreakDebugger: clearing engine orphan flag");
            s_engineOrphaned.store(false);
        }
    }

    std::ostringstream oss;
    oss << "Debugger interrupt requested (SetInterrupt).\n";
    if (wasOrphaned) {
        oss << "Previous engine-busy (orphan) state was cleared.\n";
    }
    try {
        MCP_LOG_INFO("BreakDebugger: executing .break");
        std::string out = ExecuteWinDbgCommand(".break", Constants::QUICK_TIMEOUT_MS);
        if (!out.empty()) {
            oss << out << "\n";
        } else {
            oss << ".break completed (no output).\n";
        }
        oss << "If the target was running (g), it should now be broken in.\n";
        oss << "Note: This is NOT breakpoint (bp) — use breakpoint_and_continue for bp.\n";
        const std::string result = oss.str();
        MCP_LOG_INFO("BreakDebugger: success engine_orphaned=" + std::string(s_engineOrphaned.load() ? "true" : "false"));
        McpLog::WriteBlock("INFO", "BreakDebugger result:", McpLog::Truncate(result, 4096));
        return result;
    } catch (const std::exception& e) {
        oss << ".break via MCP: " << e.what() << "\n";
        oss << "SetInterrupt was still sent. Try break_debugger again or .break manually in WinDbg.\n";
        const std::string result = oss.str();
        MCP_LOG_WARN(std::string("BreakDebugger: .break failed: ") + e.what());
        McpLog::WriteBlock("WARN", "BreakDebugger result:", McpLog::Truncate(result, 4096));
        return result;
    }
}

unsigned int CommandUtilities::GetTimeoutForCommand(const std::string& command) {
    return GetTimeoutForCategory(CategorizeCommand(command));
}

double CommandUtilities::GetLastExecutionTime() {
    std::lock_guard<std::mutex> lock(s_staticMembersMutex);
    return g_lastExecutionTime;
}

std::string CommandUtilities::GetSessionId() {
    std::lock_guard<std::mutex> lock(s_staticMembersMutex);
    if (g_sessionId.empty()) {
        g_sessionId = GenerateSessionId();
    }
    return g_sessionId;
}

std::string CommandUtilities::GenerateSessionId() {
    auto now = std::chrono::system_clock::now();
    auto time_t = std::chrono::system_clock::to_time_t(now);

    struct tm tm_info;
    localtime_s(&tm_info, &time_t);

    std::ostringstream oss;
    oss << "windbg_session_" << std::put_time(&tm_info, "%Y%m%d_%H%M%S");

    std::random_device rd;
    std::mt19937 gen(rd());
    std::uniform_int_distribution<> dis(1000, 9999);
    oss << "_" << dis(gen);

    return oss.str();
}
