const assert = require('node:assert/strict');
const fs = require('node:fs');
const path = require('node:path');
const test = require('node:test');
const vm = require('node:vm');

const root = path.resolve(__dirname, '../../..');
const repository = 'libretro/virtualjaguar-libretro';
const workflows = path.join(root, '.github/workflows');
const source = fs.readFileSync(path.join(workflows, 'app-package.yml'), 'utf8');

function route(job, { variable = 'on', event = 'push', ref = 'refs/heads/develop', repo = repository, head = repository, branch = 'ci/feature', base = 'develop', arch = 'arm64' } = {}) {
  const body = source.split(`\n  ${job}:\n`)[1];
  const expression = body.match(/^    runs-on: >-((?:\n      [^\n]+)+)/m)[1].trim().replace(/\n +/g, ' ').slice(3, -2);
  return vm.runInNewContext(expression, {
    startsWith: (s, prefix) => s.startsWith(prefix),
    vars: { VJ_WINARM_RUNNER: variable },
    matrix: { arch, os: arch === 'arm64' ? 'windows-11-arm' : 'windows-latest' },
    github: { repository: repo, ref, base_ref: event === 'pull_request' ? base : '', event_name: event, event: { pull_request: { head: { ref: branch, repo: { full_name: head } } } } },
  });
}

for (const job of ['windows-smoke', 'windows-emulated-smoke']) {
  test(`${job}: the Studio Windows VM takes trusted events only, and only when opted in`, () => {
    const hosted = 'windows-11-arm';
    assert.equal(route(job), 'vj-winarm');
    assert.equal(route(job, { event: 'workflow_dispatch' }), 'vj-winarm');
    assert.equal(route(job, { event: 'pull_request', ref: 'refs/pull/1/merge' }), 'vj-winarm');
    for (const variable of ['', 'off']) assert.equal(route(job, { variable }), hosted);
    assert.equal(route(job, { event: 'pull_request', head: 'fork/repo' }), hosted);
    assert.equal(route(job, { event: 'pull_request', branch: 'release/3.18.0' }), hosted);
    assert.equal(route(job, { event: 'pull_request', base: 'release/3.18.0' }), hosted);
    assert.equal(route(job, { event: 'pull_request_target' }), hosted);
    assert.equal(route(job, { ref: 'refs/tags/v3.17.0' }), hosted);
    assert.equal(route(job, { ref: 'refs/heads/release/3.17.0' }), hosted);
    assert.equal(route(job, { repo: 'fork/repo' }), hosted);
  });
}

test('windows-smoke: the x64 row stays on the hosted runner', () => {
  assert.equal(route('windows-smoke', { arch: 'x64' }), 'windows-latest');
});

test('only the two smoke jobs may name the Studio Windows VM', () => {
  const uses = fs.readdirSync(workflows).filter(f => /\.ya?ml$/.test(f))
    .flatMap(f => fs.readFileSync(path.join(workflows, f), 'utf8').match(/'vj-winarm'/g) || []);
  assert.equal(uses.length, 2);
});
