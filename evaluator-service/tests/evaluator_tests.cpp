// Tests for the JSON helper and the code runner. They run real programs, so
// Python, Node.js, g++ and gcc must be on PATH.

#include <atomic>
#include <chrono>
#include <cstdlib>
#include <functional>
#include <iostream>
#include <string>
#include <thread>
#include <vector>

#include "evaluator.hpp"

static int failures = 0;

static void check(bool ok, const std::string& what, const std::string& detail = "") {
    if (ok) return;
    ++failures;
    std::cout << "    FAILED: " << what << (detail.empty() ? "" : "\n      got: " + detail) << std::endl;
}

static void test(const std::string& name, const std::function<void()>& body) {
    const int before = failures;
    const auto start = std::chrono::steady_clock::now();
    body();
    const auto ms = std::chrono::duration_cast<std::chrono::milliseconds>(std::chrono::steady_clock::now() - start).count();
    std::cout << (failures == before ? "ok    " : "FAIL  ") << name << " (" << ms << " ms)" << std::endl;
}

static SimpleJson::ParsedTestCase io(const std::string& input, const std::string& expected) {
    SimpleJson::ParsedTestCase tc;
    tc.id = "t";
    tc.input = input;
    tc.expectedOutput = expected;
    return tc;
}

static ExecutionReport run(const std::string& language, const std::string& code,
                           const std::string& input = "", const std::string& expected = "", int timeLimitMs = 5000) {
    return CodeEvaluator::evaluate(language, code, {io(input, expected)}, timeLimitMs);
}

static void expectStatus(const ExecutionReport& r, const std::string& status) {
    check(r.status == status, "status should be " + status, r.toJson().substr(0, 600));
}

static bool contains(const std::string& text, const std::string& part) {
    return text.find(part) != std::string::npos;
}

static void jsonTests() {
    test("a string ending in a backslash doesn't swallow what follows", [] {
        const std::string body = R"({"code":"print('\\')\\","language":"python","testCases":[{"id":"1","input":"a\\","expectedOutput":"]}"}]})";
        check(SimpleJson::extractString(body, "code") == "print('\\')\\", "code", SimpleJson::extractString(body, "code"));
        check(SimpleJson::extractString(body, "language") == "python", "language");
        const auto cases = SimpleJson::extractTestCases(body);
        check(cases.size() == 1, "one test case");
        if (cases.size() == 1) {
            check(cases[0].input == "a\\", "input", cases[0].input);
            check(cases[0].expectedOutput == "]}", "expected output", cases[0].expectedOutput);
        }
    });
    test("unicode escapes become UTF-8", [] {
        check(SimpleJson::unescapeString(R"(\u0041\u00e9\u20ac\ud83d\ude00)") == "A\xC3\xA9\xE2\x82\xAC\xF0\x9F\x98\x80", "decoded text");
        check(SimpleJson::unescapeString(R"(\ud83d)") == "\xEF\xBF\xBD", "a lone surrogate is replaced");
    });
    test("control characters are escaped in output", [] {
        check(SimpleJson::escapeString(std::string("a\x01\x1b\n\0", 5)) == "a\\u0001\\u001b\\n\\u0000", "escaped text",
              SimpleJson::escapeString(std::string("a\x01\x1b\n\0", 5)));
    });
    test("several test cases, with brackets and quotes inside strings", [] {
        const auto cases = SimpleJson::extractTestCases(
            R"({"testCases":[{"id":"a","input":"[1, 2]\n\"}","expectedOutput":"x","isHidden":true},{"id":"b","input":"","expectedOutput":"y"}]})");
        check(cases.size() == 2, "two cases");
        if (cases.size() == 2) {
            check(cases[0].input == "[1, 2]\n\"}", "first input", cases[0].input);
            check(cases[0].isHidden && !cases[1].isHidden, "hidden flags");
        }
    });
}

static void languageTests() {
    struct Sample { const char* language; const char* code; };
    const std::vector<Sample> samples = {
        {"python", "print(sum(map(int, input().split())))"},
        {"javascript", "const s = require('fs').readFileSync(0, 'utf8');\nconsole.log(s.split(' ').reduce((a, b) => a + Number(b), 0));"},
        {"cpp", "#include <iostream>\nint main() { int a, b; std::cin >> a >> b; std::cout << a + b << std::endl; }"},
        {"c", "#include <stdio.h>\nint main(void) { int a, b; if (scanf(\"%d %d\", &a, &b) != 2) return 1; printf(\"%d\\n\", a + b); return 0; }"},
    };
    for (const auto& s : samples) {
        test(std::string(s.language) + ": correct and wrong answers", [&] {
            const auto r = CodeEvaluator::evaluate(s.language, s.code, {io("2 3", "5"), io("2 3", "6")}, 5000);
            expectStatus(r, "WRONG_ANSWER");
            check(r.passedTestCases == 1 && r.details[0].passed && !r.details[1].passed, "only the first case passes", r.toJson());
            check(r.peakMemoryKb > 0, "memory is reported");
        });
    }
    test("a crash is a runtime error with its message", [] {
        const auto r = run("python", "raise ValueError('boom')");
        expectStatus(r, "RUNTIME_ERROR");
        check(contains(r.details[0].error, "ValueError: boom"), "traceback", r.details[0].error);
        expectStatus(run("cpp", "#include <cstdlib>\nint main() { std::abort(); }"), "RUNTIME_ERROR");
    });
    test("a compile error is reported with the compiler's message", [] {
        const auto r = run("cpp", "int main() { return undefined_name; }");
        expectStatus(r, "COMPILATION_ERROR");
        check(contains(r.compilationError, "undefined_name"), "message", r.compilationError);
    });
    test("an unknown language is rejected", [] { expectStatus(run("ruby", "puts 1"), "COMPILATION_ERROR"); });
}

static void limitTests() {
    test("an endless loop is stopped at the time limit", [] {
        const auto r = run("python", "while True: pass", "", "", 500);
        expectStatus(r, "TIME_LIMIT_EXCEEDED");
        check(r.details[0].executionTimeMs >= 500 && r.details[0].executionTimeMs < 2000, "elapsed time",
              std::to_string(r.details[0].executionTimeMs));
    });
    test("endless output is capped", [] {
        const auto r = run("python", "while True: print('x' * 1000)", "", "", 500);
        expectStatus(r, "TIME_LIMIT_EXCEEDED");
        check(r.toJson().size() < 200 * 1024, "report size", std::to_string(r.toJson().size()));
    });
    test("large input is delivered whole, or ignored safely", [] {
        const std::string big(400 * 1024, 'a');
        expectStatus(run("python", "import sys\nprint(len(sys.stdin.read()))", big, std::to_string(big.size())), "ACCEPTED");
        expectStatus(run("python", "print('done')", big, "done"), "ACCEPTED");
    });
    test("using too much memory is stopped", [] {
        const auto r = run("cpp", "#include <vector>\n#include <cstdio>\nint main() { std::vector<char> v; for (int i = 0; i < 90; ++i) v.resize(v.size() + 10000000, 1); printf(\"%zu\", v.size()); }");
        expectStatus(r, "RUNTIME_ERROR");
#ifndef _WIN32
        check(contains(r.details[0].error, "Memory Limit Exceeded"), "message", r.details[0].error);
        const auto js = run("javascript", "const a = []; while (true) a.push(new Array(1000).fill(Math.random()));");
        expectStatus(js, "RUNTIME_ERROR");
        check(contains(js.details[0].error, "Memory Limit Exceeded"), "JavaScript message", js.details[0].error.substr(0, 400));
#endif
    });
    test("concurrent submissions don't affect each other", [] {
        std::atomic<int> accepted{0};
        std::vector<std::thread> threads;
        for (int i = 0; i < 8; ++i) {
            threads.emplace_back([i, &accepted] {
                const std::string n = std::to_string(i);
                if (run("python", "print(int(input()) * 2)", n, std::to_string(i * 2), 9000).status == "ACCEPTED") ++accepted;
            });
        }
        for (auto& t : threads) t.join();
        check(accepted == 8, "all accepted", std::to_string(accepted));
    });
}

#ifndef _WIN32
static void linuxTests() {
    test("a fork bomb gets nowhere", [] {
        const auto r = run("c", "#include <unistd.h>\nint main(void) { for (;;) fork(); }", "", "", 500);
        expectStatus(r, "TIME_LIMIT_EXCEEDED");
        check(r.details[0].executionTimeMs < 1000, "stopped on time", std::to_string(r.details[0].executionTimeMs));
    });
    test("submitted code can't start processes, but can use threads", [] {
        expectStatus(run("python",
            "import os, subprocess, threading\n"
            "def attempt(f):\n"
            "    try: f(); return 'allowed'\n"
            "    except PermissionError: return 'denied'\n"
            "def thread():\n"
            "    t = threading.Thread(target=print, args=('hello from a thread',)); t.start(); t.join()\n"
            "print(attempt(os.fork), attempt(lambda: subprocess.run(['true'])), attempt(thread))",
            "", "hello from a thread denied denied allowed"), "ACCEPTED");
        expectStatus(run("cpp",
            "#include <thread>\n#include <iostream>\nint main() { int x = 0; std::thread([&] { x = 7; }).join(); std::cout << x; }",
            "", "7"), "ACCEPTED");
    });
    test("a thread bomb is stopped", [] {
        const auto r = run("c", "#include <pthread.h>\n#include <unistd.h>\nvoid* f(void* p) { pause(); return p; }\n"
                                "int main(void) { pthread_t t; for (;;) pthread_create(&t, 0, f, 0); }", "", "", 3000);
        expectStatus(r, "RUNTIME_ERROR");
        check(contains(r.details[0].error, "Thread Limit Exceeded"), "message", r.details[0].error);
    });
    test("submitted code can't signal the evaluator, leave its group or open sockets", [] {
        const auto r = run("python",
            "import os, socket\n"
            "def attempt(f):\n"
            "    try: f(); return 'allowed'\n"
            "    except PermissionError: return 'denied'\n"
            "print(attempt(lambda: os.kill(os.getppid(), 0)), attempt(lambda: os.kill(-1, 0)),\n"
            "      attempt(os.setsid), attempt(socket.socket), attempt(lambda: os.kill(os.getpid(), 0)))",
            "", "denied denied denied denied allowed");
        expectStatus(r, "ACCEPTED");
    });
    test("submitted code doesn't see the evaluator's environment", [] {
        ::setenv("EVALUATOR_TOKEN", "secret-value", 1);
        expectStatus(run("python", "import os\nprint(os.environ.get('EVALUATOR_TOKEN'))", "", "None"), "ACCEPTED");
        ::unsetenv("EVALUATOR_TOKEN");
    });
}
#endif

int main() {
    jsonTests();
    languageTests();
    limitTests();
#ifndef _WIN32
    linuxTests();
#endif
    std::cout << (failures ? std::to_string(failures) + " check(s) failed" : "All tests passed") << std::endl;
    return failures ? 1 : 0;
}
