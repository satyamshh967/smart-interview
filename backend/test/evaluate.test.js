// Runs the real gateway against the real evaluator. Build the evaluator first:
//   cmake -S evaluator-service -B evaluator-service/build && cmake --build evaluator-service/build
import test, { after, before } from 'node:test';
import assert from 'node:assert/strict';
import { spawn } from 'node:child_process';
import fs from 'node:fs';
import net from 'node:net';
import os from 'node:os';
import path from 'node:path';
import { fileURLToPath } from 'node:url';

const root = path.resolve(path.dirname(fileURLToPath(import.meta.url)), '../..');
const exe = process.platform === 'win32' ? 'evaluator_service.exe' : 'evaluator_service';
const evaluatorBin = process.env.EVALUATOR_BIN || path.join(root, 'evaluator-service/build', exe);
const problems = JSON.parse(fs.readFileSync(path.join(root, 'backend/src/data/problems.json'), 'utf8'));
const TOKEN = 'test-token';

// CI sets REQUIRE_EVALUATOR so a missing binary fails instead of skipping
const skip = !fs.existsSync(evaluatorBin) && !process.env.REQUIRE_EVALUATOR && 'evaluator is not built';

const children = [];
let dataDir;
let gateway;
let evaluator;

const freePort = () => new Promise((resolve, reject) => {
  const server = net.createServer();
  server.once('error', reject);
  server.listen(0, '127.0.0.1', () => {
    const { port } = server.address();
    server.close(() => resolve(port));
  });
});

async function start(command, args, env, healthUrl) {
  const child = spawn(command, args, { env: { ...process.env, ...env }, stdio: ['ignore', 'ignore', 'inherit'] });
  children.push(child);
  for (let i = 0; i < 100; i++) {
    if (child.exitCode !== null) throw new Error(`${command} exited with ${child.exitCode}`);
    const up = await fetch(healthUrl).then(r => r.ok, () => false);
    if (up) return;
    await new Promise(r => setTimeout(r, 50));
  }
  throw new Error(`${command} did not start`);
}

const post = (url, body, headers = {}) => fetch(url, {
  method: 'POST',
  headers: { 'Content-Type': 'application/json', ...headers },
  body: JSON.stringify(body)
});

const submit = body => post(`${gateway}/api/submission/evaluate`, body);

before(async () => {
  if (skip) return;
  dataDir = fs.mkdtempSync(path.join(os.tmpdir(), 'gateway-test-'));
  const evaluatorPort = await freePort();
  const gatewayPort = await freePort();
  evaluator = `http://127.0.0.1:${evaluatorPort}`;
  gateway = `http://127.0.0.1:${gatewayPort}`;
  await start(evaluatorBin, [String(evaluatorPort)], { EVALUATOR_TOKEN: TOKEN }, `${evaluator}/health`);
  await start(process.execPath, [path.join(root, 'backend/src/server.js')], {
    PORT: String(gatewayPort),
    DATA_DIR: dataDir,
    EVALUATOR_URL: evaluator,
    EVALUATOR_TOKEN: TOKEN,
    EVAL_RATE_LIMIT_PER_MIN: '1000'
  }, `${gateway}/api/health/live`);
});

after(async () => {
  await Promise.all(children.map(child => new Promise(resolve => {
    if (child.exitCode !== null) return resolve();
    child.once('exit', resolve);
    child.kill();
  })));
  if (dataDir) fs.rmSync(dataDir, { recursive: true, force: true });
});

for (const problem of problems) {
  test(`${problem.title}: the Python solution passes every test case`, { skip }, async () => {
    const res = await submit({ problemId: problem.id, language: 'python', code: problem.starterCode.python });
    assert.equal(res.status, 200);
    const { evaluation } = await res.json();
    assert.equal(evaluation.status, 'ACCEPTED', JSON.stringify(evaluation));
    assert.equal(evaluation.totalTestCases, problem.sampleTestCases.length + problem.hiddenTestCases.length);
  });
}

test('a hard-coded C++ answer fails, and hidden tests are not revealed', { skip }, async () => {
  const problem = problems.find(p => p.title === 'Two Sum');
  const code = '#include <iostream>\nint main() { std::cout << "[0, 1]\\n"; }';
  const sample = await (await submit({ problemId: problem.id, language: 'cpp', code, isSampleOnly: true })).json();
  assert.equal(sample.evaluation.totalTestCases, problem.sampleTestCases.length);
  assert.equal(sample.evaluation.details[0].passed, true);

  const { evaluation } = await (await submit({ problemId: problem.id, language: 'cpp', code })).json();
  assert.equal(evaluation.status, 'WRONG_ANSWER');
  const hidden = evaluation.details.filter(d => d.isHidden);
  assert.equal(hidden.length, problem.hiddenTestCases.length);
  for (const detail of hidden) {
    assert.equal(detail.input, '[hidden]');
    assert.equal(detail.expectedOutput, '[hidden]');
  }
});

test('invalid submissions are rejected', { skip }, async () => {
  const problemId = problems[0].id;
  assert.equal((await submit({ problemId, language: 'ruby', code: 'puts 1' })).status, 400);
  assert.equal((await submit({ problemId, language: 'python', code: ' ' })).status, 400);
  assert.equal((await submit({ problemId: 'nope', language: 'python', code: 'print(1)' })).status, 404);
});

test('the evaluator refuses callers without the token', { skip }, async () => {
  const body = { language: 'python', code: 'print(1)', testCases: [{ id: '1', input: '', expectedOutput: '1' }] };
  assert.equal((await post(`${evaluator}/evaluate`, body)).status, 403);
  assert.equal((await post(`${evaluator}/evaluate`, body, { 'X-Evaluator-Token': 'wrong' })).status, 403);
  assert.equal((await post(`${evaluator}/evaluate`, body, { 'X-Evaluator-Token': TOKEN, 'Content-Type': 'text/plain' })).status, 415);
  const ok = await post(`${evaluator}/evaluate`, body, { 'X-Evaluator-Token': TOKEN });
  assert.equal((await ok.json()).status, 'ACCEPTED');
});

// Root can read any process, so this only holds for a normal user, as in the Docker image
const skipTokenTest = skip || (process.platform !== 'linux' && 'Linux only') || (process.getuid() === 0 && 'running as root');
test("submitted code can't read the evaluator's token", { skip: skipTokenTest }, async () => {
  const code = [
    'import os',
    'found = os.environ.get("EVALUATOR_TOKEN")',
    'try: found = found or open(f"/proc/{os.getppid()}/environ").read()',
    'except PermissionError: pass',
    'print(found)'
  ].join('\n');
  const body = { language: 'python', code, testCases: [{ id: '1', input: '', expectedOutput: 'None' }] };
  const result = await (await post(`${evaluator}/evaluate`, body, { 'X-Evaluator-Token': TOKEN })).json();
  assert.equal(result.status, 'ACCEPTED', JSON.stringify(result));
});
