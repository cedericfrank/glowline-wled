// Builds cue.cpp with the host C++ compiler ($CXX, else c++) and reports each of its cases as one test.
import { test } from 'node:test';
import assert from 'node:assert/strict';
import { spawnSync } from 'node:child_process';
import { mkdtempSync, rmSync } from 'node:fs';
import { tmpdir } from 'node:os';
import { join, dirname } from 'node:path';
import { fileURLToPath } from 'node:url';

const here = dirname(fileURLToPath(import.meta.url));
const json = join(here, '../../../../../wled00/src/dependencies/json');

test('REQ-282: a cue on top changes nothing', async (t) => {
  const dir = mkdtempSync(join(tmpdir(), 'glowline-cue-'));
  try {
    const bin = join(dir, 'cue');
    const build = spawnSync(process.env.CXX || 'c++',
      ['-std=c++17', '-O1', '-Wall', '-Wextra', '-Werror', '-isystem', json, '-o', bin, join(here, 'cue.cpp')], { encoding: 'utf8' });
    assert.equal(build.status, 0, build.stderr);
    const run = spawnSync(bin, { encoding: 'utf8' });
    const lines = run.stdout.split('\n').filter((l) => /^(ok|FAIL) /.test(l));
    assert.equal(lines.length, 22, `the test program stopped early: ${run.stdout}${run.stderr}`);
    for (const line of lines) {
      const [, verdict, name, why] = line.match(/^(ok|FAIL) (.*?)(?: => (.*))?$/);
      await t.test(name, () => assert.ok(verdict === 'ok', why));
    }
  } finally {
    rmSync(dir, { recursive: true, force: true });
  }
});
