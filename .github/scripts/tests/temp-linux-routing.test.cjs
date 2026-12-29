const assert = require('node:assert/strict');
const fs = require('node:fs');
const path = require('node:path');
const test = require('node:test');
const vm = require('node:vm');

const workflows = ['c-cpp', 'ir-ab', 'acid-test', 'microbench', 'jaguar-demos', 'regression-test'];
const root = path.resolve(__dirname, '../../..');
const ref = 'refs/pull/1096/merge';
const mapping = JSON.stringify({ refs: [ref], 'ubuntu-latest': 'vj-linux-x64' });

for (const workflow of workflows) {
  const source = fs.readFileSync(path.join(root, '.github/workflows', `${workflow}.yml`), 'utf8')
    .replace(/runs-on: >-((?:\n      [^\n]+)+)/g, (_, lines) => 'runs-on: ' + lines.trim().replace(/\n +/g, ' '));
  const expressions = [...source.matchAll(/^\s*runs-on: \$\{\{ (.+) \}\}$/gm)]
    .map(match => match[1]).filter(expression => expression.includes('VJ_TEMP_RUNNERS'));
  test(`${workflow}: Linux routing preserves ref, trust and architecture boundaries`, () => {
    assert.ok(expressions.length > 0);
    for (const expression of expressions) {
      const run = (overrides = {}) => {
        const github = {
          ref, event_name: 'pull_request', repository: 'libretro/virtualjaguar-libretro',
          event: { pull_request: { head: { ref: 'ci/test', repo: { full_name: 'libretro/virtualjaguar-libretro' } } } },
          ...overrides.github,
        };
        return vm.runInNewContext(expression, {
          github, startsWith: (s, prefix) => s.startsWith(prefix), matrix: { config: { os: overrides.os || 'ubuntu-latest' } },
          vars: { VJ_TEMP_RUNNERS: overrides.mapping ?? mapping, VJ_STUDIO_RUNNER: 'off' },
          fromJSON: JSON.parse, contains: (list, value) => list.includes(value),
        });
      };
      assert.equal(run(), 'vj-linux-x64');
      assert.equal(run({ mapping: '' }), 'ubuntu-latest');
      assert.equal(run({ mapping: JSON.stringify({ refs: [ref] }) }), 'ubuntu-latest');
      assert.equal(run({ github: { ref: 'refs/pull/9999/merge' } }), 'ubuntu-latest');
      assert.equal(run({ github: { event_name: 'pull_request_target' } }), 'ubuntu-latest');
      assert.equal(run({ github: { event: { pull_request: { head: { ref: 'ci/test', repo: { full_name: 'fork/repo' } } } } } }), 'ubuntu-latest');
      if (expression.includes('matrix.config.os')) {
        for (const os of ['ubuntu-24.04-arm', 'ubuntu-22.04', 'macos-latest', 'windows-latest']) {
          assert.equal(run({ os }), os);
        }
      }
    }
  });
}

for (const workflow of ['app', 'app-package', 'c-cpp', 'regression-test', 'jaguar-demos', 'release']) {
  test(`${workflow}: dedicated Studio routes are opt-in and exclude untrusted or publishing refs`, () => {
    const yaml = fs.readFileSync(path.join(root, '.github/workflows', `${workflow}.yml`), 'utf8');
    const routes = [...yaml.matchAll(/runs-on: >-((?:\n      [^\n]+)+)/g)]
      .map(m => m[1].trim().slice(3, -2)).filter(e => e.includes('vj-studio-'));
    assert.ok(routes.length);
    for (const expr of routes) {
      const repo = 'libretro/virtualjaguar-libretro';
      const run = (os, event = 'push', branch = 'refs/heads/develop', head = repo, enabled = 'on', extra = {}) =>
        vm.runInNewContext(expr, {
          github: { repository: repo, ref: branch, event_name: event,
            event: { pull_request: { head: { ref: 'ci/feature', repo: { full_name: head } } } } },
          matrix: { config: { os, cc: 'gcc', make_platform: workflow === 'release' ? 'ios-arm64' : '', ...extra } },
          vars: { VJ_STUDIO_LINUX: enabled, VJ_STUDIO_MAC: enabled, VJ_STUDIO_RUNNER: 'off' },
          fromJSON: JSON.parse, contains: (a, b) => a.includes(b), startsWith: (s, prefix) => s.startsWith(prefix),
        });
      for (const [os, label] of [['ubuntu-latest', 'vj-studio-ubuntu24-x64'], ['macos-latest', 'vj-studio-macos-arm64']]) {
        if (!expr.includes(label)) continue;
        assert.equal(run(os), label);
        assert.equal(run(os, 'pull_request', ref), workflow === 'release' ? os : label);
        assert.equal(run(os, 'pull_request', ref, 'fork/repo'), os);
        assert.equal(run(os, 'pull_request_target'), os);
        assert.equal(run(os, 'push', 'refs/tags/v3.17.0'), os);
        assert.equal(run(os, 'push', 'refs/heads/release/3.17.0'), os);
        assert.equal(run(os, 'push', 'refs/heads/develop', repo, 'off'), os);
        if (expr.includes('matrix.config.os')) {
          for (const other of ['ubuntu-22.04', 'ubuntu-24.04-arm', 'windows-latest'])
            assert.equal(run(other), other);
        }
      }
    }
  });
}

test('JaguarDemos smoke checks the serial build without a second parallel link', () => {
  const yaml = fs.readFileSync(path.join(root, '.github/workflows/jaguar-demos.yml'), 'utf8');
  const smoke = yaml.slice(yaml.indexOf('  smoke:'), yaml.indexOf('  full:'));
  assert.match(smoke, /export VJ_EXPECT_BUILD\s+VJ_EXPECT_BUILD="\$\(\.\/scripts\/build-id\.sh\)"/);
  assert.match(smoke, /bash test\/jaguar-demos\/run\.sh smoke \.\/virtualjaguar_libretro\.so/);
  assert.doesNotMatch(smoke, /make jaguar-demos-smoke/);
});
