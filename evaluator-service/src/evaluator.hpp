#pragma once

#include <string>
#include <vector>
#include <chrono>
#include <fstream>
#include <filesystem>
#include <algorithm>
#include <iostream>
#include <sstream>
#include <random>
#include <thread>
#include <mutex>
#include <cstdint>

#ifdef _WIN32
#include <windows.h>
#include <psapi.h>
#else
#include "posix_runner.hpp"
#endif

#include "json_helper.hpp"

namespace fs = std::filesystem;

struct TestCaseOutput {
    std::string id;
    bool passed = false;
    std::string input;
    std::string expectedOutput;
    std::string actualOutput;
    long long executionTimeMs = 0;
    long long memoryKb = 0;
    std::string error;
    bool isHidden = false;

    std::string toJson() const {
        std::ostringstream ss;
        ss << "{"
           << "\"id\":\"" << SimpleJson::escapeString(id) << "\","
           << "\"passed\":" << (passed ? "true" : "false") << ","
           << "\"input\":\"" << SimpleJson::escapeString(input) << "\","
           << "\"expectedOutput\":\"" << SimpleJson::escapeString(isHidden ? "[Hidden Test Case]" : expectedOutput) << "\","
           << "\"actualOutput\":\"" << SimpleJson::escapeString(isHidden && !passed ? "[Output Hidden]" : actualOutput) << "\","
           << "\"executionTimeMs\":" << executionTimeMs << ","
           << "\"memoryKb\":" << memoryKb << ","
           << "\"error\":\"" << SimpleJson::escapeString(error) << "\","
           << "\"isHidden\":" << (isHidden ? "true" : "false")
           << "}";
        return ss.str();
    }
};

struct ExecutionReport {
    std::string status = "ACCEPTED"; // ACCEPTED, WRONG_ANSWER, TIME_LIMIT_EXCEEDED, COMPILATION_ERROR, RUNTIME_ERROR
    int totalTestCases = 0;
    int passedTestCases = 0;
    long long totalExecutionTimeMs = 0;
    long long peakMemoryKb = 0;
    std::string compilationError;
    std::vector<TestCaseOutput> details;

    std::string toJson() const {
        std::ostringstream ss;
        ss << "{"
           << "\"status\":\"" << status << "\","
           << "\"totalTestCases\":" << totalTestCases << ","
           << "\"passedTestCases\":" << passedTestCases << ","
           << "\"totalExecutionTimeMs\":" << totalExecutionTimeMs << ","
           << "\"peakMemoryKb\":" << peakMemoryKb << ",";
        if (!compilationError.empty()) {
            ss << "\"compilationError\":\"" << SimpleJson::escapeString(compilationError) << "\",";
        }
        ss << "\"details\":[";
        for (size_t i = 0; i < details.size(); ++i) {
            if (i > 0) ss << ",";
            ss << details[i].toJson();
        }
        ss << "]}";
        return ss.str();
    }
};

class CodeEvaluator {
public:
    static ExecutionReport evaluate(const std::string& language,
                                    const std::string& code,
                                    const std::vector<SimpleJson::ParsedTestCase>& testCases,
                                    int timeLimitMs = 3000) {
        ExecutionReport report;
        report.totalTestCases = (int)testCases.size();

        fs::path tempDir;
        if (!createRunDirectory(tempDir)) {
            report.status = "RUNTIME_ERROR";
            report.compilationError = "Evaluator could not create an isolated working directory";
            return report;
        }

        std::string lang = toLower(language);
        std::vector<std::string> execCommand;

        // Pre-compilation / Setup
        if (lang == "python" || lang == "py") {
            fs::path srcFile = tempDir / "solution.py";
            std::ofstream out(srcFile);
            out << code;
            out.close();
            execCommand = {PYTHON, srcFile.string()};
        } else if (lang == "javascript" || lang == "js" || lang == "node") {
            fs::path srcFile = tempDir / "solution.js";
            std::ofstream out(srcFile);
            out << code;
            out.close();
            #ifdef _WIN32
            execCommand = {"node", srcFile.string()};
#else
            // V8 grows its heap lazily; this makes it collect before the process limit is reached
            execCommand = {"node", "--max-old-space-size=160", srcFile.string()};
#endif
        } else if (lang == "cpp" || lang == "c++") {
            fs::path srcFile = tempDir / "solution.cpp";
            fs::path exeFile = tempDir / EXE_NAME;
            std::ofstream out(srcFile);
            out << code;
            out.close();

            std::vector<std::string> compCmd = {"g++", "-O2", srcFile.string(), "-o", exeFile.string()};
            std::string compErr;
            bool ok = runCompiler(compCmd, tempDir.string(), compErr);
            if (!ok || !fs::exists(exeFile)) {
                report.status = "COMPILATION_ERROR";
                report.compilationError = compErr.empty() ? "Compilation failed" : compErr;
                cleanup(tempDir);
                return report;
            }
            execCommand = {exeFile.string()};
        } else if (lang == "c") {
            fs::path srcFile = tempDir / "solution.c";
            fs::path exeFile = tempDir / EXE_NAME;
            std::ofstream out(srcFile);
            out << code;
            out.close();

            std::vector<std::string> compCmd = {"gcc", "-O2", srcFile.string(), "-o", exeFile.string()};
            std::string compErr;
            bool ok = runCompiler(compCmd, tempDir.string(), compErr);
            if (!ok || !fs::exists(exeFile)) {
                report.status = "COMPILATION_ERROR";
                report.compilationError = compErr.empty() ? "Compilation failed" : compErr;
                cleanup(tempDir);
                return report;
            }
            execCommand = {exeFile.string()};
        } else {
            report.status = "COMPILATION_ERROR";
            report.compilationError = "Unsupported language: " + language;
            cleanup(tempDir);
            return report;
        }

        // Run each testcase
        for (const auto& tc : testCases) {
            TestCaseOutput res;
            res.id = tc.id;
            res.input = tc.input;
            res.expectedOutput = tc.expectedOutput;
            res.isHidden = tc.isHidden;

            runProcessWithLimits(execCommand, tempDir.string(), tc.input, timeLimitMs, res);
            report.details.push_back(res);

            report.totalExecutionTimeMs += res.executionTimeMs;
            if (res.memoryKb > report.peakMemoryKb) {
                report.peakMemoryKb = res.memoryKb;
            }

            if (res.passed) {
                report.passedTestCases++;
            } else if (report.status == "ACCEPTED") {
                if (res.error.find("Time Limit Exceeded") != std::string::npos) {
                    report.status = "TIME_LIMIT_EXCEEDED";
                } else if (!res.error.empty() && res.error.find("Runtime Error") != std::string::npos) {
                    report.status = "RUNTIME_ERROR";
                } else {
                    report.status = "WRONG_ANSWER";
                }
            }
        }

        cleanup(tempDir);
        return report;
    }

private:
#ifdef _WIN32
    static constexpr const char* PYTHON = "python";
    static constexpr const char* EXE_NAME = "solution.exe";
#else
    static constexpr const char* PYTHON = "python3";
    static constexpr const char* EXE_NAME = "solution";
#endif

    static std::string toLower(std::string s) {
        std::transform(s.begin(), s.end(), s.begin(), [](unsigned char c){ return std::tolower(c); });
        return s;
    }

    static std::string normalize(const std::string& str) {
        std::string s = str;
        s.erase(0, s.find_first_not_of(" \t\r\n"));
        s.erase(s.find_last_not_of(" \t\r\n") + 1);

        std::string out;
        bool inSpace = false;
        for (char c : s) {
            if (c == '\r') continue;
            if (c == ' ' || c == '\t' || c == '\n') {
                if (!inSpace) {
                    out += ' ';
                    inSpace = true;
                }
            } else {
                out += c;
                inSpace = false;
            }
        }
        return out;
    }

    static void cleanup(const fs::path& p) {
        std::error_code ec;
        fs::remove_all(p, ec);
    }

    // ---------------------------------------------------------------------
    // Process execution
    // ---------------------------------------------------------------------
    static constexpr size_t MAX_CAPTURE_BYTES = 64 * 1024;          // per stream
    static constexpr unsigned long long RUN_MEMORY_LIMIT = 256ull * 1024 * 1024;
    static constexpr unsigned long long COMPILE_MEMORY_LIMIT = 1024ull * 1024 * 1024;
    static constexpr unsigned long RUN_PROCESS_LIMIT = 4;      // allows interpreter helpers, blocks fork bombs
    static constexpr unsigned long RUN_THREAD_LIMIT = 64;      // Linux only; Node.js itself uses about a dozen
    static constexpr unsigned long COMPILE_PROCESS_LIMIT = 8;  // g++ driver + cc1plus + as + ld
    static constexpr int COMPILE_TIMEOUT_MS = 15000;

    static bool createRunDirectory(fs::path& out) {
        std::random_device rd;
        std::ostringstream id;
        id << "eval_" << std::hex << rd() << rd() << rd() << rd();
        out = fs::temp_directory_path() / id.str();
        std::error_code ec;
        // create_directory (not create_directories) fails if it already exists: never reuse a directory
        return fs::create_directory(out, ec) && !ec;
    }

    struct RunOutcome {
        bool launched = false;
        bool timedOut = false;
        bool memoryExceeded = false;
        bool threadLimitExceeded = false; // Linux only
        unsigned long exitCode = 0; // DWORD on Windows, 128 + signal on Linux
        std::string stdoutData;
        std::string stderrData;
        long long elapsedMs = 0;
        long long peakMemoryKb = 0;
    };

#ifdef _WIN32
    /** Joins arguments into a command line. Paths are ours and never contain quotes. */
    static std::string toCommandLine(const std::vector<std::string>& args) {
        std::string line;
        for (const auto& a : args) {
            if (!line.empty()) line += ' ';
            line += a.find_first_of(" \\/") == std::string::npos ? a : "\"" + a + "\"";
        }
        return line;
    }

    /** Reads a pipe to EOF, keeping at most MAX_CAPTURE_BYTES (the rest is drained and discarded). */
    static void drainPipe(HANDLE h, std::string& out) {
        char buffer[4096];
        DWORD bytesRead = 0;
        while (ReadFile(h, buffer, sizeof(buffer), &bytesRead, NULL) && bytesRead != 0) {
            if (out.size() < MAX_CAPTURE_BYTES) {
                out.append(buffer, std::min<size_t>(bytesRead, MAX_CAPTURE_BYTES - out.size()));
            }
        }
    }

    /**
     * Pipe creation through CreateProcess is serialized so a child launched for one
     * submission can never inherit pipe handles that belong to a concurrent submission.
     */
    static std::mutex& spawnMutex() {
        static std::mutex m;
        return m;
    }

    /**
     * Runs a command inside a Job Object that caps active processes and total memory,
     * blocks UI access, and is terminated as a whole (including grandchildren) on
     * timeout or completion. stdin is fed and stdout/stderr are drained concurrently,
     * so large inputs/outputs can neither deadlock the runner nor exhaust memory.
     */
    static RunOutcome runLimited(const std::vector<std::string>& args, const std::string& workingDir,
                               const std::string& input, int timeoutMs,
                               DWORD processLimit, unsigned long long memoryLimit) {
        RunOutcome out;

        HANDLE hJob = CreateJobObjectA(NULL, NULL);
        if (!hJob) return out;
        JOBOBJECT_EXTENDED_LIMIT_INFORMATION li;
        ZeroMemory(&li, sizeof(li));
        li.BasicLimitInformation.LimitFlags = JOB_OBJECT_LIMIT_KILL_ON_JOB_CLOSE |
                                              JOB_OBJECT_LIMIT_ACTIVE_PROCESS |
                                              JOB_OBJECT_LIMIT_JOB_MEMORY |
                                              JOB_OBJECT_LIMIT_DIE_ON_UNHANDLED_EXCEPTION;
        li.BasicLimitInformation.ActiveProcessLimit = processLimit;
        li.JobMemoryLimit = (SIZE_T)memoryLimit;
        SetInformationJobObject(hJob, JobObjectExtendedLimitInformation, &li, sizeof(li));
        JOBOBJECT_BASIC_UI_RESTRICTIONS ui;
        ui.UIRestrictionsClass = JOB_OBJECT_UILIMIT_ALL;
        SetInformationJobObject(hJob, JobObjectBasicUIRestrictions, &ui, sizeof(ui));

        SECURITY_ATTRIBUTES sa;
        sa.nLength = sizeof(SECURITY_ATTRIBUTES);
        sa.bInheritHandle = TRUE;
        sa.lpSecurityDescriptor = NULL;

        HANDLE hIn_Rd = NULL, hIn_Wr = NULL, hOut_Rd = NULL, hOut_Wr = NULL, hErr_Rd = NULL, hErr_Wr = NULL;
        PROCESS_INFORMATION pi;
        ZeroMemory(&pi, sizeof(pi));
        BOOL success = FALSE;
        {
            std::lock_guard<std::mutex> lock(spawnMutex());
            if (!CreatePipe(&hIn_Rd, &hIn_Wr, &sa, 0) ||
                !CreatePipe(&hOut_Rd, &hOut_Wr, &sa, 0) ||
                !CreatePipe(&hErr_Rd, &hErr_Wr, &sa, 0)) {
                for (HANDLE h : {hIn_Rd, hIn_Wr, hOut_Rd, hOut_Wr, hErr_Rd, hErr_Wr}) if (h) CloseHandle(h);
                CloseHandle(hJob);
                return out;
            }
            // Parent-side ends must never be inherited
            SetHandleInformation(hIn_Wr, HANDLE_FLAG_INHERIT, 0);
            SetHandleInformation(hOut_Rd, HANDLE_FLAG_INHERIT, 0);
            SetHandleInformation(hErr_Rd, HANDLE_FLAG_INHERIT, 0);

            STARTUPINFOA si;
            ZeroMemory(&si, sizeof(si));
            si.cb = sizeof(si);
            si.hStdInput = hIn_Rd;
            si.hStdOutput = hOut_Wr;
            si.hStdError = hErr_Wr;
            si.dwFlags |= STARTF_USESTDHANDLES;

            std::string cmdCopy = toCommandLine(args);
            success = CreateProcessA(NULL, cmdCopy.data(), NULL, NULL, TRUE,
                                     CREATE_SUSPENDED | CREATE_NO_WINDOW, NULL,
                                     workingDir.empty() ? NULL : workingDir.c_str(), &si, &pi);
            // Child-side ends are no longer needed in this process
            CloseHandle(hIn_Rd);
            CloseHandle(hOut_Wr);
            CloseHandle(hErr_Wr);
        }

        if (!success) {
            CloseHandle(hIn_Wr);
            CloseHandle(hOut_Rd);
            CloseHandle(hErr_Rd);
            CloseHandle(hJob);
            return out;
        }

        if (!AssignProcessToJobObject(hJob, pi.hProcess)) {
            // Never run user code outside the job
            TerminateProcess(pi.hProcess, 1);
            CloseHandle(pi.hProcess);
            CloseHandle(pi.hThread);
            CloseHandle(hIn_Wr);
            CloseHandle(hOut_Rd);
            CloseHandle(hErr_Rd);
            CloseHandle(hJob);
            return out;
        }
        out.launched = true;

        std::thread writer([hIn_Wr, &input] {
            size_t offset = 0;
            while (offset < input.size()) {
                DWORD written = 0;
                DWORD chunk = (DWORD)std::min<size_t>(input.size() - offset, 64 * 1024);
                if (!WriteFile(hIn_Wr, input.data() + offset, chunk, &written, NULL) || written == 0) break;
                offset += written;
            }
            CloseHandle(hIn_Wr);
        });
        std::thread outReader([hOut_Rd, &out] { drainPipe(hOut_Rd, out.stdoutData); });
        std::thread errReader([hErr_Rd, &out] { drainPipe(hErr_Rd, out.stderrData); });

        auto startTime = std::chrono::steady_clock::now();
        ResumeThread(pi.hThread);
        DWORD waitRes = WaitForSingleObject(pi.hProcess, (DWORD)timeoutMs);
        out.elapsedMs = std::chrono::duration_cast<std::chrono::milliseconds>(
            std::chrono::steady_clock::now() - startTime).count();
        out.timedOut = (waitRes == WAIT_TIMEOUT);

        // Kill the whole tree: grandchildren holding inherited pipe ends die too,
        // so the reader threads always reach EOF.
        TerminateJobObject(hJob, 1);
        WaitForSingleObject(pi.hProcess, 2000);

        writer.join();
        outReader.join();
        errReader.join();

        GetExitCodeProcess(pi.hProcess, &out.exitCode);

        JOBOBJECT_EXTENDED_LIMIT_INFORMATION usage;
        ZeroMemory(&usage, sizeof(usage));
        if (QueryInformationJobObject(hJob, JobObjectExtendedLimitInformation, &usage, sizeof(usage), NULL)) {
            out.peakMemoryKb = (long long)(usage.PeakJobMemoryUsed / 1024);
            out.memoryExceeded = usage.PeakJobMemoryUsed >= (memoryLimit / 100) * 98;
        }

        CloseHandle(pi.hProcess);
        CloseHandle(pi.hThread);
        CloseHandle(hOut_Rd);
        CloseHandle(hErr_Rd);
        CloseHandle(hJob);
        return out;
    }
#else
    static RunOutcome runLimited(const std::vector<std::string>& args, const std::string& workingDir,
                                 const std::string& input, int timeoutMs,
                                 unsigned long processLimit, unsigned long long memoryLimit) {
        posix_runner::Limits limits;
        limits.timeoutMs = timeoutMs;
        // Windows caps the number of processes; here submitted code gets none beyond its own
        limits.allowSubprocesses = processLimit != RUN_PROCESS_LIMIT;
        limits.threadLimit = limits.allowSubprocesses ? 0 : RUN_THREAD_LIMIT;
        limits.memoryLimit = memoryLimit;
        // Node reserves far more address space than it uses, so it can't have this limit
        limits.addressSpaceLimit = args[0] == "node" ? 0 : std::max(1024ull * 1024 * 1024, memoryLimit * 2);
        limits.fileSizeLimit = 64ull * 1024 * 1024;
        limits.maxCaptureBytes = MAX_CAPTURE_BYTES;

        posix_runner::Result r = posix_runner::run(args, workingDir, input, limits);
        RunOutcome out;
        out.launched = r.launched;
        out.timedOut = r.timedOut;
        out.memoryExceeded = r.memoryExceeded ||
            (r.signal != 0 && r.stderrData.find("JavaScript heap out of memory") != std::string::npos);
        out.threadLimitExceeded = r.threadLimitExceeded;
        out.exitCode = (unsigned long)r.exitCode;
        out.stdoutData = std::move(r.stdoutData);
        out.stderrData = std::move(r.stderrData);
        out.elapsedMs = r.elapsedMs;
        out.peakMemoryKb = r.peakMemoryKb;
        return out;
    }
#endif

    static bool runCompiler(const std::vector<std::string>& cmd, const std::string& workingDir, std::string& output) {
        RunOutcome r = runLimited(cmd, workingDir, "", COMPILE_TIMEOUT_MS, COMPILE_PROCESS_LIMIT, COMPILE_MEMORY_LIMIT);
        if (!r.launched) {
            output = "Failed to launch compilation process";
            return false;
        }
        if (r.timedOut) {
            output = "Compilation timed out";
            return false;
        }
        if (r.memoryExceeded) {
            output = "Compilation exceeded the memory limit";
            return false;
        }
        output = r.stderrData + r.stdoutData;
        return r.exitCode == 0;
    }

    static void runProcessWithLimits(const std::vector<std::string>& cmd,
                                     const std::string& workingDir,
                                     const std::string& input,
                                     int timeoutMs,
                                     TestCaseOutput& result) {
        RunOutcome r = runLimited(cmd, workingDir, input, timeoutMs, RUN_PROCESS_LIMIT, RUN_MEMORY_LIMIT);
        result.executionTimeMs = r.elapsedMs;
        result.memoryKb = r.peakMemoryKb;

        if (!r.launched) {
            result.passed = false;
            result.error = "Runtime Error: failed to start the runner process";
            return;
        }
        if (r.timedOut) {
            result.passed = false;
            result.error = "Time Limit Exceeded (> " + std::to_string(timeoutMs) + "ms)";
            return;
        }

        result.actualOutput = r.stdoutData;
        while (!result.actualOutput.empty() && (result.actualOutput.back() == '\n' || result.actualOutput.back() == '\r')) {
            result.actualOutput.pop_back();
        }

        if (r.memoryExceeded) {
            result.passed = false;
            result.error = "Runtime Error: Memory Limit Exceeded (" + std::to_string(RUN_MEMORY_LIMIT / (1024 * 1024)) + " MB)";
            return;
        }
        if (r.threadLimitExceeded) {
            result.passed = false;
            result.error = "Runtime Error: Thread Limit Exceeded (" + std::to_string(RUN_THREAD_LIMIT) + ")";
            return;
        }
        if (r.exitCode != 0) {
            result.passed = false;
            result.error = "Runtime Error (code " + std::to_string(r.exitCode) + "): " + r.stderrData;
            return;
        }

        result.passed = (normalize(result.expectedOutput) == normalize(result.actualOutput));
        if (!result.passed && !r.stderrData.empty()) {
            result.error = r.stderrData;
        }
    }
};
