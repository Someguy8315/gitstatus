// End-to-end tests for the daemon protocol. Run after ./build -w (or the Windows CMake build) with:
// node --test tests/gitstatus.test.js
import { pathToFileURL } from 'node:url';
import assert from 'node:assert/strict';
import { spawn, execFileSync } from 'node:child_process';
import { randomBytes } from 'node:crypto';
import { once } from 'node:events';
import { existsSync, mkdtempSync, mkdirSync, renameSync, statSync, writeFileSync, rmSync, symlinkSync } from 'node:fs';
import { createConnection } from 'node:net';
import { tmpdir } from 'node:os';
import { resolve, join } from 'node:path';
import { test } from 'node:test';

const windows = process.platform === 'win32';
const binary = resolve(process.env.GITSTATUS_TEST_DAEMON ||
  (windows ? 'obj/gitstatusd.exe' : 'usrbin/gitstatusd'));
const fields = ['id', 'ok', 'workdir', 'commit', 'branch', 'remoteBranch', 'remote',
  'remoteUrl', 'action', 'index', 'staged', 'unstaged', 'conflicted', 'untracked',
  'ahead', 'behind', 'stashes', 'tag', 'unstagedDeleted', 'stagedNew', 'stagedDeleted',
  'pushRemote', 'pushUrl', 'pushAhead', 'pushBehind', 'skipWorktree', 'assumeUnchanged',
  'encoding', 'summary'];

for (const threads of [1, 8]) {
  test(`daemon status and cache refresh (${threads} threads)`, { timeout: 60000 }, async (t) => {
    const root = mkdtempSync(join(tmpdir(), 'gitstatus-test-'));
    const env = { ...process.env, HOME: root, XDG_CONFIG_HOME: root,
      GIT_CONFIG_NOSYSTEM: '1', GIT_CONFIG_GLOBAL: '/dev/null',
      GIT_AUTHOR_NAME: 'Test', GIT_AUTHOR_EMAIL: 'test@example.com',
      GIT_COMMITTER_NAME: 'Test', GIT_COMMITTER_EMAIL: 'test@example.com' };
    // Do not let the caller's Git environment select a different repository/index.
    for (const key of ['GIT_DIR', 'GIT_WORK_TREE', 'GIT_INDEX_FILE', 'GIT_COMMON_DIR']) delete env[key];
    const repo = join(root, 'repo');
    mkdirSync(repo);
    const git = (...args) => execFileSync('git', ['-C', repo, ...args], { env, encoding: 'utf8', stdio: ['ignore', 'pipe', 'pipe'] }).trim();
    const put = (path, text = 'contents\n') => writeFileSync(join(repo, path), text);
    const daemon = spawn(binary, ['-t', String(threads), '-s', '-1', '-u', '-1', '-c', '-1', '-d', '-1'], { env });
    let log = '';
    let buffer = '';
    let pending;
    daemon.stderr.on('data', data => { log += data; });
    daemon.stdout.on('data', data => {
      buffer += data;
      const end = buffer.indexOf('\x1e');
      if (end < 0) return;
      const record = buffer.slice(0, end).split('\x1f');
      buffer = buffer.slice(end + 1);
      const waiter = pending;
      pending = undefined;
      waiter?.resolve(Object.fromEntries(fields.map((name, i) => [name, record[i]])));
    });
    daemon.on('exit', code => pending?.reject(new Error(`daemon exited ${code}\n${log}`)));
    daemon.on('error', error => pending?.reject(error));
    t.after(async () => {
      if (daemon.exitCode === null) {
        const exited = once(daemon, 'exit');
        daemon.stdin.end();
        await exited;
      }
      rmSync(root, { recursive: true, force: true });
    });
    let serial = 0;
    const oneShot = (args = [], dir = repo) => {
      const output = execFileSync(binary, ['-t', String(threads), ...args], {
        env, input: `once\x1f${dir}\x1e`, encoding: 'utf8', timeout: 10000,
        stdio: ['pipe', 'pipe', 'pipe'],
      }).replace(/\x1e$/, '').split('\x1f');
      return Object.fromEntries(fields.map((name, i) => [name, output[i]]));
    };
    const query = async (dir = repo, expected = {}) => {
      const id = String(++serial);
      const response = await new Promise((resolve, reject) => {
        const timer = setTimeout(() => reject(new Error(`query timed out\n${log}`)), 10000);
        pending = { resolve: value => { clearTimeout(timer); resolve(value); }, reject: error => { clearTimeout(timer); reject(error); } };
        daemon.stdin.write(`${id}\x1f${dir}\x1e`);
      });
      assert.equal(response.id, id);
      for (const [key, value] of Object.entries(expected)) {
        // The Windows daemon returns workdirs with forward slashes.
        const want = key === 'workdir' && windows ? String(value).replaceAll('\\', '/') : String(value);
        assert.equal(response[key], want, `${key}: ${JSON.stringify(response)}\n${log}`);
      }
      return response;
    };

    await query(root, { ok: 0 });
    git('init', '-b', 'main');
    await query(repo, { ok: 1, branch: 'main', commit: '', index: 0, staged: 0, untracked: 0 });
    put('tracked');
    git('add', '.');
    await query(repo, { staged: 1, stagedNew: 1 });
    git('commit', '-m', 'initial');
    const initial = git('rev-parse', 'HEAD');
    await query(repo, { commit: initial, summary: 'initial', staged: 0, unstaged: 0, untracked: 0 });

    put('tracked', 'changed\n');
    put('new');
    await query(repo, { staged: 0, unstaged: 1, untracked: 1 });
    git('add', '.');
    await query(repo, { staged: 2, stagedNew: 1, unstaged: 0, untracked: 0 });
    git('commit', '-m', 'second');
    git('tag', '-a', 'v-test', '-m', 'tag');
    git('pack-refs', '--all');
    await query(repo, { staged: 0, tag: 'v-test' });
    git('tag', '-d', 'v-test');
    await query(repo, { tag: '' });

    git('remote', 'add', 'origin', 'https://example.com/test.git');
    git('update-ref', 'refs/remotes/origin/main', initial);
    git('config', 'branch.main.remote', 'origin');
    git('config', 'branch.main.merge', 'refs/heads/main');
    git('config', 'branch.main.pushRemote', 'origin');
    await query(repo, { remote: 'origin', remoteBranch: 'main', ahead: 1, behind: 0, pushRemote: 'origin', pushAhead: 1 });
    git('config', 'remote.origin.url', 'https://example.com/changed.git');
    await query(repo, { remoteUrl: 'https://example.com/changed.git', pushUrl: 'https://example.com/changed.git' });
    git('config', '--unset', 'branch.main.pushRemote');
    git('config', 'remote.pushDefault', 'origin');
    await query(repo, { pushRemote: 'origin', pushAhead: 1 });
    git('config', 'branch.main.remote', '.');
    git('config', 'branch.main.pushRemote', '.');
    await query(repo, { remote: '.', remoteBranch: 'main', remoteUrl: '', ahead: 0, behind: 0,
      pushRemote: '.', pushUrl: '', pushAhead: 0, pushBehind: 0 });
    git('config', 'branch.main.remote', 'origin');
    git('config', '--unset', 'branch.main.pushRemote');

    put('.gitignore', '*.ignored\n!keep.ignored\n');
    git('add', '.gitignore');
    git('commit', '-m', 'ignores');
    put('drop.ignored');
    put('keep.ignored');
    await query(repo, { untracked: 1 });
    git('config', 'status.showUntrackedFiles', 'false');
    await query(repo, { untracked: 0 });
    git('config', 'status.showUntrackedFiles', 'true');
    await query(repo, { untracked: 1 });
    rmSync(join(repo, 'keep.ignored'));

    mkdirSync(join(repo, 'nested'));
    put('nested/.gitignore', '!unignored.ignored\n');
    git('add', 'nested/.gitignore');
    git('commit', '-m', 'nested ignores');
    put('nested/unignored.ignored');
    assert.equal(git('status', '--porcelain'), '?? nested/unignored.ignored');
    await query(repo, { untracked: 1 });
    rmSync(join(repo, 'nested/unignored.ignored'));
    mkdirSync(join(repo, 'empty'));
    mkdirSync(join(repo, 'ignored-only'));
    put('ignored-only/drop.ignored');
    await query(repo, { untracked: 0 });

    // Notify callbacks must see final typechange classifications, not provisional deltas.
    rmSync(join(repo, 'tracked'));
    mkdirSync(join(repo, 'tracked'));
    put('tracked/child');
    await query(repo, { unstaged: 1, unstagedDeleted: 0, untracked: 0 });
    rmSync(join(repo, 'tracked'), { recursive: true });
    git('restore', 'tracked');
    rmSync(join(repo, 'nested'), { recursive: true });
    put('nested');
    await query(repo, { unstaged: 1, unstagedDeleted: 1, untracked: 0 });
    rmSync(join(repo, 'nested'));
    git('restore', 'nested');

    mkdirSync(join(repo, 'b'));
    put('b/known');
    put('b.c');
    git('add', 'b', 'b.c');
    git('commit', '-m', 'range boundary');
    put('b/known', 'changed\n');
    put('b.c', 'changed\n');
    await query(repo, { unstaged: 2 });
    git('restore', 'b', 'b.c');

    put('intent');
    git('add', '-N', 'intent');
    await query(repo, { staged: 0, unstaged: 1, stagedNew: 0 });
    git('add', 'intent');
    await query(repo, { staged: 1, stagedNew: 1, unstaged: 0 });
    git('commit', '-m', 'intent');
    git('update-index', '--skip-worktree', 'intent');
    git('update-index', '--assume-unchanged', 'new');
    await query(repo, { skipWorktree: 1, assumeUnchanged: 1 });
    git('update-index', '--no-skip-worktree', 'intent');
    git('update-index', '--no-assume-unchanged', 'new');
    git('update-index', '--index-version', '4');
    await query(repo, { skipWorktree: 0, assumeUnchanged: 0, staged: 0 });

    rmSync(join(repo, 'tracked'));
    await query(repo, { unstaged: 1, unstagedDeleted: 1 });
    git('add', '-u');
    await query(repo, { staged: 1, stagedDeleted: 1, unstaged: 0 });
    git('restore', '--staged', 'tracked');
    git('restore', 'tracked');
    put('tracked', 'stash change\n');
    git('stash', 'push', '-m', 'test stash');
    await query(repo, { stashes: 1, unstaged: 0 });
    git('stash', 'drop');
    await query(repo, { stashes: 0 });

    const worktree = join(root, 'worktree');
    git('worktree', 'add', '-b', 'linked', worktree);
    await query(worktree, { ok: 1, branch: 'linked', workdir: worktree, staged: 0 });
    await query(`:${join(worktree, '.git')}`, { ok: 1, branch: 'linked', workdir: worktree });
    await query(`:${join(repo, '.git')}`, { ok: 1, branch: 'main', workdir: repo });

    const child = join(root, 'child');
    git('init', '-b', 'main', child);
    writeFileSync(join(child, 'child-file'), 'child\n');
    git('-C', child, 'add', '.');
    git('-C', child, 'commit', '-m', 'child');
    git('-c', 'protocol.file.allow=always', 'submodule', 'add', child, 'sub');
    git('commit', '-m', 'submodule');
    await query(repo, { staged: 0, unstaged: 0 });
    await query(join(repo, 'sub'), { ok: 1, branch: 'main', workdir: join(repo, 'sub') });
    await query(`:${join(repo, 'sub', '.git')}`, { ok: 1, branch: 'main', workdir: join(repo, 'sub') });
    writeFileSync(join(repo, 'sub', 'child-file'), 'dirty child\n');
    await query(repo, { unstaged: 0 }); // Submodule workdir dirt is intentionally ignored.
    git('-C', join(repo, 'sub'), 'restore', 'child-file');
    const link = join(root, 'link');
    symlinkSync(repo, link);
    await query(link, { ok: 1, branch: 'main', staged: 0 });
    git('checkout', '--detach');
    await query(repo, { branch: '', ok: 1 });
    git('checkout', 'main');

    // More than 512 paths in several directories exercises parallel diff shards.
    for (let d = 0; d < 4; ++d) {
      mkdirSync(join(repo, `dir${d}`));
      for (let i = 0; i < 300; ++i) put(`dir${d}/${String(i).padStart(3, '0')}`);
    }
    git('add', '.');
    git('commit', '-m', 'many files');
    git('tag', '-a', 'parallel-tag', '-m', 'packed annotated tag');
    git('pack-refs', '--all');
    git('repack', '-ad');
    await query(repo, { staged: 0, unstaged: 0, untracked: 0, tag: 'parallel-tag' });
    for (let d = 0; d < 4; ++d) {
      put(`dir${d}/100`, 'staged\n');
      git('add', `dir${d}/100`);
      put(`dir${d}/200`, 'unstaged\n');
      put(`dir${d}/untracked`);
    }
    for (let i = 0; i < 10; ++i) await query(repo, { staged: 4, unstaged: 4, untracked: 4 });
    const limited = oneShot();
    for (const key of ['staged', 'unstaged', 'untracked']) assert.equal(limited[key], '1', key);
    git('config', 'core.ignoreCase', 'true');
    const insensitive = oneShot(['-s', '-1', '-u', '-1', '-d', '-1']);
    for (const key of ['staged', 'unstaged', 'untracked']) assert.equal(insensitive[key], '4', key);
    git('config', 'core.ignoreCase', 'false');
    git('add', '.');
    git('commit', '-m', 'changes');

    git('checkout', '-b', 'other');
    put('tracked', 'other\n');
    git('commit', '-am', 'other');
    git('checkout', 'main');
    put('tracked', 'main\n');
    git('commit', '-am', 'main');
    assert.throws(() => git('merge', 'other'));
    await query(repo, { action: 'merge', conflicted: 1 });
    git('merge', '--abort');
    await query(repo, { action: '', conflicted: 0, staged: 0, unstaged: 0 });

    const shallow = join(root, 'shallow');
    git('clone', '--no-local', '--depth=1', '--branch=main', repo, shallow);
    await query(shallow, { ok: 1, branch: 'main', ahead: 0, behind: 0 });
    git('-C', shallow, 'commit', '--allow-empty', '-m', 'shallow commit');
    await query(shallow, { ahead: 1, behind: 0 });
    // These repository extensions no longer need the old fork's allowlist patch.
    git('-C', shallow, 'config', 'core.repositoryFormatVersion', '1');
    git('-C', shallow, 'config', 'extensions.preciousObjects', 'true');
    git('-C', shallow, 'config', 'extensions.noop', 'true');
    assert.equal(oneShot([], shallow).ok, '1');

    // A zero index checksum cannot identify index contents across requests.
    git('config', 'index.skipHash', 'true');
    put('skip-hash-1');
    git('add', 'skip-hash-1');
    await query(repo, { staged: 1, stagedNew: 1 });
    put('skip-hash-2');
    git('add', 'skip-hash-2');
    await query(repo, { staged: 2, stagedNew: 2 });
  });
}

test('extended paths and submodule queries', { timeout: 60000 }, async (t) => {
  const root = mkdtempSync(join(tmpdir(), 'gitstatus-ext-'));
  const env = { ...process.env, HOME: root, XDG_CONFIG_HOME: root,
    GIT_CONFIG_NOSYSTEM: '1', GIT_CONFIG_GLOBAL: '/dev/null',
    GIT_AUTHOR_NAME: 'Test', GIT_AUTHOR_EMAIL: 'test@example.com',
    GIT_COMMITTER_NAME: 'Test', GIT_COMMITTER_EMAIL: 'test@example.com' };
  for (const key of ['GIT_DIR', 'GIT_WORK_TREE', 'GIT_INDEX_FILE', 'GIT_COMMON_DIR']) delete env[key];
  const repo = join(root, 'repo');
  mkdirSync(repo);
  const git = (cwd, ...args) => execFileSync('git', ['-C', cwd, ...args],
    { env, encoding: 'utf8', stdio: ['ignore', 'pipe', 'pipe'] }).trim();

  const daemon = spawn(binary, ['-t', '4', '-s', '-1', '-u', '-1', '-c', '-1', '-d', '-1'], { env });
  let log = '';
  let buffer = '';
  let pending;
  daemon.stderr.on('data', data => { log += data; });
  daemon.stdout.on('data', data => {
    buffer += data;
    const end = buffer.indexOf('\x1e');
    if (end < 0) return;
    const record = buffer.slice(0, end).split('\x1f');
    buffer = buffer.slice(end + 1);
    const waiter = pending;
    pending = undefined;
    waiter?.resolve(record);
  });
  daemon.on('exit', code => pending?.reject(new Error(`daemon exited ${code}\n${log}`)));
  daemon.on('error', error => pending?.reject(error));
  t.after(async () => {
    if (daemon.exitCode === null) {
      const exited = once(daemon, 'exit');
      daemon.stdin.end();
      await exited;
    }
    rmSync(root, { recursive: true, force: true });
  });

  let serial = 0;
  const rawQuery = (dir, nodiff = '0', flags = '') => {
    const id = String(++serial);
    const msg = flags ? `${id}\x1f${dir}\x1f${nodiff}\x1f${flags}\x1e` : `${id}\x1f${dir}\x1f${nodiff}\x1e`;
    return new Promise((resolvePromise, reject) => {
      const timer = setTimeout(() => reject(new Error(`query timed out\n${log}`)), 10000);
      pending = {
        resolve: rec => { clearTimeout(timer); assert.equal(rec[0], id); resolvePromise(rec); },
        reject: err => { clearTimeout(timer); reject(err); },
      };
      daemon.stdin.write(msg);
    });
  };
  const parseSubs = (field) => field ? field.split('\n').map(line => {
    const [path, state, expected, head, branch, tag, action, staged, unstaged, conflicted, untracked] = line.split('\t');
    return { path, state, expected, head, branch, tag, action,
      staged: Number(staged), unstaged: Number(unstaged), conflicted: Number(conflicted), untracked: Number(untracked) };
  }) : [];

  // Unborn repo with staged file.
  git(repo, 'init', '-b', 'main');
  writeFileSync(join(repo, 'a.txt'), 'a\n');
  git(repo, 'add', 'a.txt');
  let rec = await rawQuery(repo, '0', 'p');
  assert.equal(rec.length, 30);
  assert.equal(rec[29], 'SA a.txt');
  git(repo, 'commit', '-m', 'init');

  // Staged add/modify/delete, unstaged modify/delete, untracked, and simultaneous staged+unstaged.
  writeFileSync(join(repo, 'b.txt'), 'b\n');
  writeFileSync(join(repo, 'c.txt'), 'c\n');
  git(repo, 'add', '.');
  git(repo, 'commit', '-m', 'more');

  writeFileSync(join(repo, 'a.txt'), 'a-staged\n');
  git(repo, 'add', 'a.txt');
  writeFileSync(join(repo, 'a.txt'), 'a-unstaged\n');
  writeFileSync(join(repo, 'new-staged.txt'), 'ns\n');
  git(repo, 'add', 'new-staged.txt');
  rmSync(join(repo, 'b.txt'));
  git(repo, 'add', '-u', 'b.txt');
  rmSync(join(repo, 'c.txt'));
  writeFileSync(join(repo, 'untracked.txt'), 'u\n');

  // Warm the staged cache WITHOUT 'p' first, then query WITH 'p' to verify staged paths are not missed.
  rec = await rawQuery(repo, '0', '');
  assert.equal(rec.length, 29);
  rec = await rawQuery(repo, '0', 'p');
  assert.equal(rec.length, 30);
  const paths = rec[29].split('\n');
  assert.deepEqual(paths, [
    'SM a.txt',
    'UM a.txt',
    'SD b.txt',
    'UD c.txt',
    'SA new-staged.txt',
    '?? untracked.txt',
  ]);

  git(repo, 'add', '.');
  git(repo, 'commit', '-m', 'clean');
  rec = await rawQuery(repo, '0', 'p');
  assert.equal(rec[29], '');

  // Merge conflict reported as CC.
  git(repo, 'checkout', '-b', 'side');
  writeFileSync(join(repo, 'a.txt'), 'side\n');
  git(repo, 'commit', '-am', 'side');
  git(repo, 'checkout', 'main');
  writeFileSync(join(repo, 'a.txt'), 'main\n');
  git(repo, 'commit', '-am', 'main');
  assert.throws(() => git(repo, 'merge', 'side'));
  rec = await rawQuery(repo, '0', 'p');
  assert.ok(rec[29].split('\n').includes('CC a.txt'), rec[29]);
  git(repo, 'merge', '--abort');

  // Submodules: nested, dirty, moved HEAD, and uninitialized.
  const nestedSrc = join(root, 'nested-src');
  mkdirSync(nestedSrc);
  git(nestedSrc, 'init', '-b', 'main');
  writeFileSync(join(nestedSrc, 'n.txt'), 'n\n');
  git(nestedSrc, 'add', '.');
  git(nestedSrc, 'commit', '-m', 'nested');
  git(nestedSrc, 'tag', 'v-nested');
  const nestedOid = git(nestedSrc, 'rev-parse', 'HEAD');

  const subSrc = join(root, 'sub-src');
  mkdirSync(subSrc);
  git(subSrc, 'init', '-b', 'main');
  writeFileSync(join(subSrc, 's.txt'), 's\n');
  git(subSrc, 'add', '.');
  git(subSrc, 'commit', '-m', 'sub1');
  git(subSrc, '-c', 'protocol.file.allow=always', 'submodule', 'add', nestedSrc, 'inner');
  git(subSrc, 'commit', '-m', 'add inner');
  const subOid = git(subSrc, 'rev-parse', 'HEAD');

  const uninitSrc = join(root, 'uninit-src');
  mkdirSync(uninitSrc);
  git(uninitSrc, 'init', '-b', 'main');
  writeFileSync(join(uninitSrc, 'u.txt'), 'u\n');
  git(uninitSrc, 'add', '.');
  git(uninitSrc, 'commit', '-m', 'uninit');
  const uninitOid = git(uninitSrc, 'rev-parse', 'HEAD');

  git(repo, '-c', 'protocol.file.allow=always', 'submodule', 'add', subSrc, 'sub');
  git(repo, '-c', 'protocol.file.allow=always', 'submodule', 'add', uninitSrc, 'uninit');
  git(repo, '-c', 'protocol.file.allow=always', 'submodule', 'update', '--init', '--recursive');
  git(repo, 'commit', '-m', 'add submodules');
  git(repo, 'submodule', 'deinit', '-f', 'uninit');

  // Direct submodule query ('s'): sees sub and uninit, not sub/inner.
  rec = await rawQuery(repo, '0', 's');
  assert.equal(rec.length, 31);
  assert.equal(rec[29], '');
  let subs = parseSubs(rec[30]);
  assert.deepEqual(subs.map(s => [s.path, s.state]), [['sub', '='], ['uninit', '-']]);
  assert.equal(subs[0].expected, subOid);
  assert.equal(subs[0].head, subOid);
  assert.equal(subs[1].expected, uninitOid);
  assert.equal(subs[1].head, '');

  // Dirty + moved HEAD in sub, and recursive query ('r') sees sub/inner too.
  writeFileSync(join(repo, 'sub', 's.txt'), 'modified\n');
  writeFileSync(join(repo, 'sub', 'extra.txt'), 'extra\n');
  writeFileSync(join(repo, 'sub', 'inner', 'n.txt'), 'dirty-inner\n');
  rec = await rawQuery(repo, '0', 'psr');
  subs = parseSubs(rec[30]);
  assert.deepEqual(subs.map(s => s.path), ['sub', 'sub/inner', 'uninit']);
  assert.equal(subs[0].state, '=');
  assert.equal(subs[0].unstaged, 2); // s.txt and inner
  assert.equal(subs[0].untracked, 1);
  assert.equal(subs[1].state, '=');
  assert.equal(subs[1].expected, nestedOid);
  assert.equal(subs[1].tag, 'v-nested');
  assert.equal(subs[1].unstaged, 1);
  assert.equal(subs[2].state, '-');

  // Moving sub HEAD turns state into '+'.
  git(join(repo, 'sub'), 'commit', '--allow-empty', '-m', 'ahead');
  const movedOid = git(join(repo, 'sub'), 'rev-parse', 'HEAD');
  rec = await rawQuery(repo, '1', 'r'); // no-diff mode skips dirty scans, keeps OIDs and states.
  subs = parseSubs(rec[30]);
  assert.equal(subs[0].state, '+');
  assert.equal(subs[0].expected, subOid);
  assert.equal(subs[0].head, movedOid);
  assert.equal(subs[0].unstaged, 0);
  assert.equal(subs[1].unstaged, 0);

  // Only display queries walk history. Annotated ancestors outrank exact lightweight tags.
  const sub = join(repo, 'sub');
  git(sub, 'tag', '-a', 'release/base', '-m', 'base', 'HEAD~1');
  git(sub, 'tag', 'exact');
  git(sub, 'pack-refs', '--all');
  assert.equal(parseSubs((await rawQuery(repo, '1', 'rd'))[30])[0].tag, git(sub, 'describe'));
  git(sub, 'config', 'core.abbrev', '11');
  assert.equal(parseSubs((await rawQuery(repo, '1', 'rd'))[30])[0].tag, git(sub, 'describe'));
  git(sub, 'tag', '-a', 'release/tip', '-m', 'new');
  assert.equal(parseSubs((await rawQuery(repo, '1', 'rd'))[30])[0].tag, 'release/tip');
  git(sub, 'tag', '-d', 'release/tip');
  assert.equal(parseSubs((await rawQuery(repo, '1', 'rd'))[30])[0].tag, git(sub, 'describe'));
  assert.equal(parseSubs((await rawQuery(repo, '1', 'r'))[30])[0].tag, 'exact');
  git(sub, 'checkout', '--detach', 'HEAD~2');
  assert.equal(parseSubs((await rawQuery(repo, '1', 'sd'))[30])[0].tag, git(sub, 'describe', '--contains'));

  // The nearest tag wins even if the walk by date finds several others first.
  const commitAt = (day, ...args) => execFileSync('git', ['-C', sub, ...args],
    { env: { ...env, GIT_AUTHOR_DATE: `2020-01-${day}T00:00:00Z`, GIT_COMMITTER_DATE: `2020-01-${day}T00:00:00Z` }, stdio: 'ignore' });
  git(sub, 'checkout', '-q', '--orphan', 'many-tags');
  commitAt('01', 'commit', '--allow-empty', '-m', 'root');
  const orphan = git(sub, 'rev-parse', 'HEAD');
  for (let i = 0; i < 8; ++i) commitAt('02', 'commit', '--allow-empty', '-m', `old ${i}`);
  git(sub, 'tag', '-a', 'nearest', '-m', 'nearest');
  for (let i = 10; i < 16; ++i) {
    git(sub, 'checkout', '-q', '-b', `side-${i}`, orphan);
    commitAt(i, 'commit', '--allow-empty', '-m', `side ${i}`);
    git(sub, 'tag', '-a', `side-tag-${i}`, '-m', 'side');
    git(sub, 'checkout', '-q', 'many-tags');
    commitAt('20', 'merge', '--no-ff', '-m', `merge ${i}`, `side-${i}`);
  }
  assert.match(git(sub, 'describe'), /^nearest-12-g/);
  assert.equal(parseSubs((await rawQuery(repo, '1', 'sd'))[30])[0].tag, git(sub, 'describe'));
  git(sub, 'checkout', '-q', '--detach', movedOid);

  // Extended flags: branches (b), tags (t, including packed tags), stashes (h), and plain/decorated log (l/L).
  git(repo, 'branch', 'alpha');
  git(repo, 'branch', 'zeta');
  git(repo, 'tag', 'v0.1');
  git(repo, 'tag', '-a', 'v0.2', '-m', 'annotated');
  git(repo, 'pack-refs', '--all');
  git(repo, 'tag', 'v0.3-loose');
  writeFileSync(join(repo, 'a.txt'), 'stash-me\n');
  git(repo, 'stash', 'push', '-m', 'saved work');
  git(repo, 'commit', '--allow-empty', '-m', 'second commit');

  const meta = await rawQuery(repo, '1', 'bthL2');
  assert.equal(meta.length, 35);
  assert.deepEqual(meta[31].split('\n'), ['alpha', 'main', 'side', 'zeta']);
  assert.deepEqual(meta[32].split('\n'), ['v0.1', 'v0.2', 'v0.3-loose']);
  assert.match(meta[33], /^stash@\{0\}: On main: saved work$/);
  const logRows = meta[34].split('\n').map(row => row.split('\t'));
  assert.equal(logRows.length, 2);
  assert.equal(logRows[0][2], 'second commit');
  assert.equal(logRows[0][1], 'HEAD -> main');
  assert.equal(logRows[1][2], 'add submodules');
  assert.ok(logRows[1][1].includes('tag: v0.1'));
  assert.ok(logRows[1][1].includes('tag: v0.2'));
  assert.ok(logRows[1][1].includes('alpha'));

  const plainLog = await rawQuery(repo, '1', 'l1');
  assert.equal(plainLog.length, 35);
  assert.equal(plainLog[31], '');
  assert.equal(plainLog[32], '');
  assert.equal(plainLog[33], '');
  assert.equal(plainLog[34].split('\n').length, 1);
  assert.equal(plainLog[34].split('\t')[1], '');
  assert.equal(plainLog[34].split('\t')[2], 'second commit');
  git(repo, 'config', 'core.abbrev', '10');
  git(repo, 'update-ref', 'refs/remotes/origin/main', 'HEAD');
  git(repo, 'symbolic-ref', 'refs/remotes/origin/HEAD', 'refs/remotes/origin/main');
  const [short, refs, subject] = (await rawQuery(repo, '1', 'L1'))[34].split('\t');
  assert.equal(`${short} (${refs.replaceAll(',', ', ')}) ${subject}`, git(repo, 'log', '--oneline', '--decorate', '-1'));

  // Git orders refs by name, whether they are packed or loose.
  for (const name of ['heads/m-packed', 'remotes/origin/develop', 'tags/m-packed']) git(repo, 'update-ref', `refs/${name}`, 'HEAD');
  git(repo, 'pack-refs', '--all');
  for (const name of ['heads/a', 'heads/z', 'remotes/origin/z', 'tags/a', 'tags/z']) git(repo, 'update-ref', `refs/${name}`, 'HEAD');
  const decorated = (await rawQuery(repo, '1', 'L2'))[34].split('\n').map(row => {
    const [oid, names, title] = row.split('\t');
    return `${oid} (${names.replaceAll(',', ', ')}) ${title}`;
  });
  assert.equal(decorated.join('\n'), git(repo, 'log', '--oneline', '--decorate', '-2'));

  // Git joins a wrapped subject without collapsing its indentation.
  git(repo, 'commit', '--allow-empty', '--cleanup=verbatim', '-m', '\n  wrapped  subject \n   second line\t\n \nbody');
  assert.equal(`[${(await rawQuery(repo, '1', 'l1'))[34].split('\t')[2]}]`, git(repo, 'log', '-1', '--format=[%s]'));

  // Commits cached while the repository was shallow must not hide the history fetched later.
  const shallow = join(root, 'shallow-log');
  git(root, 'clone', '-q', '--depth=2', pathToFileURL(repo).href, shallow);
  const subjects = async () => (await rawQuery(shallow, '1', 'l50'))[34].split('\n').map(row => row.split('\t')[2]);
  for (let i = 0; i < 2; ++i) assert.equal((await subjects()).length, 2);
  git(shallow, 'fetch', '-q', '--unshallow');
  for (let i = 0; i < 2; ++i) assert.equal((await subjects()).length, Number(git(shallow, 'rev-list', '--count', 'HEAD')));
});

test('nested submodule changes and hints for clients', { timeout: 60000 }, (t) => {
  const root = mkdtempSync(join(tmpdir(), 'gitstatus-hints-'));
  t.after(() => rmSync(root, { recursive: true, force: true }));
  const env = { ...process.env, HOME: root, USERPROFILE: root, XDG_CONFIG_HOME: root,
    GIT_CONFIG_NOSYSTEM: '1', GIT_ALLOW_PROTOCOL: 'file',
    GIT_AUTHOR_NAME: 'Test', GIT_AUTHOR_EMAIL: 'test@example.com',
    GIT_COMMITTER_NAME: 'Test', GIT_COMMITTER_EMAIL: 'test@example.com' };
  for (const key of ['GIT_DIR', 'GIT_WORK_TREE', 'GIT_INDEX_FILE', 'GIT_COMMON_DIR', 'GIT_CONFIG_GLOBAL']) delete env[key];
  // libgit2 searches these Windows locations as well as HOME and XDG_CONFIG_HOME.
  if (windows) {
    Object.assign(env, { HOMEDRIVE: root.slice(0, 2), HOMEPATH: root.slice(2), APPDATA: root, LOCALAPPDATA: root });
  }
  const git = (dir, ...args) => execFileSync('git', ['-C', join(root, dir), ...args], { env, encoding: 'utf8', stdio: ['ignore', 'pipe', 'pipe'] });
  const put = (path, text) => writeFileSync(join(root, path), text);
  for (const name of ['leaf', 'middle', 'other', 'top']) {
    mkdirSync(join(root, name));
    git(name, 'init', '-q', '-b', 'main');
    put(`${name}/file`, 'one\n');
    git(name, 'add', 'file');
    git(name, 'commit', '-qm', 'one');
  }
  git('middle', 'submodule', '--quiet', 'add', '--name', 'shared', join(root, 'leaf'), 'leaf');
  git('middle', 'commit', '-qm', 'leaf');
  git('top', 'submodule', '--quiet', 'add', '--name', 'mid', join(root, 'middle'), 'middle');
  git('top', 'submodule', '--quiet', 'add', '--name', 'shared', join(root, 'other'), 'other');
  git('top', 'submodule', '--quiet', 'update', '--init', '--recursive');
  git('top', 'commit', '-qm', 'submodules');
  // Returns the changed, conflicted and untracked counts of each submodule, clean names and settings.
  const query = (flags, diff = '0') => {
    const out = execFileSync(binary, ['-s', '-1', '-u', '-1', '-c', '-1', '-d', '-1', '-t', '4'],
      { env, encoding: 'utf8', input: `x\x1f${join(root, 'top')}\x1f${diff}\x1f${flags}\x1e`, stdio: ['pipe', 'pipe', 'ignore'] });
    const f = out.slice(0, -1).split('\x1f');
    const subs = Object.fromEntries((f[30] || '').split('\n').filter(Boolean).map(l => l.split('\t'))
      .map(c => [c[0], [c[1], ...c.slice(7)].join('')]));
    return { count: f.length, subs, clean: (f[35] || '').split('\n').filter(Boolean).sort(), settings: (f[36] || '').split('\n').filter(Boolean) };
  };

  let r = query('rc');
  assert.equal(r.count, 37);
  assert.deepEqual(r.subs, { middle: '=0000', 'middle/leaf': '=0000', other: '=0000' });
  assert.deepEqual(r.clean, ['mid', 'shared']);
  assert.deepEqual(r.settings, []);
  // An untracked file two levels down is untracked content of both submodules. The name `shared` also
  // means the leaf, which Git has to look at.
  put('top/middle/leaf/new', 'new\n');
  r = query('sc');
  assert.deepEqual(r.subs, { middle: '=0001', other: '=0000' });
  assert.deepEqual(r.clean, []);
  assert.equal(git('top', 'status', '--short'), ' ? middle\n');
  rmSync(join(root, 'top/middle/leaf/new'));
  put('top/middle/leaf/file', 'two\n');
  assert.deepEqual(query('s').subs, { middle: '=0100', other: '=0000' });
  assert.equal(git('top', 'status', '--short'), ' m middle\n');
  assert.deepEqual(query('r').subs, { middle: '=0100', 'middle/leaf': '=0100', other: '=0000' });
  assert.deepEqual(query('s', '1').subs, { middle: '=0000', other: '=0000' });
  git('top/middle/leaf', 'commit', '-qam', 'two');
  assert.deepEqual(query('s').subs, { middle: '=0100', other: '=0000' });

  // Settings from any file, but not the defaults that `git submodule init` writes.
  git('top/middle', 'submodule', '--quiet', 'update');
  put('.gitconfig', '[status]\n\tshowUntrackedFiles = no\n[alias]\n\ts = status\n[user]\n\tname = x\n');
  git('top', 'config', '-f', '.gitmodules', 'submodule.mid.ignore', 'untracked');
  r = query('c');
  assert.deepEqual(r.clean, ['shared']);
  assert.deepEqual(r.settings, ['alias.s=status', 'status.showuntrackedfiles=no', 'submodule.mid.ignore=untracked']);
  git('top', 'config', 'diff.ignoreSubmodules', 'none');
  r = query('c', '1');
  assert.deepEqual(r.clean, []);
  assert.ok(r.settings.includes('diff.ignoresubmodules=none'));
});

test('pipe server lifecycle and concurrency', { timeout: 60000 }, async (t) => {
  const root = mkdtempSync(join(tmpdir(), 'gitstatus-pipe-'));
  const env = { ...process.env, HOME: root, XDG_CONFIG_HOME: root,
    GIT_CONFIG_NOSYSTEM: '1', GIT_CONFIG_GLOBAL: '/dev/null',
    GIT_AUTHOR_NAME: 'Test', GIT_AUTHOR_EMAIL: 'test@example.com',
    GIT_COMMITTER_NAME: 'Test', GIT_COMMITTER_EMAIL: 'test@example.com' };
  for (const key of ['GIT_DIR', 'GIT_WORK_TREE', 'GIT_INDEX_FILE', 'GIT_COMMON_DIR']) delete env[key];
  const repo = join(root, 'repo');
  mkdirSync(repo);
  execFileSync('git', ['-C', repo, 'init', '-b', 'main'], { env, stdio: 'ignore' });
  writeFileSync(join(repo, 'f.txt'), 'hi\n');

  // On Windows a named pipe; elsewhere a Unix domain socket, here given as a path.
  const pipeName = windows ? `gitstatusd-test-${process.pid}-${randomBytes(4).toString('hex')}` : join(root, 'run', 'sock');
  const fullPipe = windows ? `\\\\.\\pipe\\${pipeName}` : pipeName;
  const sendPipe = (payload) => new Promise((resolvePromise, reject) => {
    const sock = createConnection(fullPipe);
    let buf = '';
    sock.on('connect', () => sock.write(payload));
    sock.on('data', chunk => {
      buf += chunk.toString('utf8');
      const end = buf.indexOf('\x1e');
      if (end >= 0) {
        sock.end();
        resolvePromise(buf.slice(0, end).split('\x1f'));
      }
    });
    sock.on('error', reject);
  });
  const waitReady = async () => {
    const deadline = Date.now() + 5000;
    while (Date.now() < deadline) {
      try { return await sendPipe('ping\x1f::ping\x1e'); }
      catch { await new Promise(r => setTimeout(r, 15)); }
    }
    throw new Error('pipe daemon did not become ready');
  };

  const daemon = spawn(binary, ['--pipe', pipeName, '-t', '4', '-s', '-1', '-u', '-1', '-c', '-1', '-d', '-1'],
    { env, stdio: ['ignore', 'ignore', 'pipe'] });
  let log = '';
  daemon.stderr.on('data', d => { log += d; });
  t.after(async () => {
    if (daemon.exitCode === null) {
      try { await sendPipe('bye\x1f::shutdown\x1e'); } catch {}
      if (daemon.exitCode === null) daemon.kill();
    }
    rmSync(root, { recursive: true, force: true });
  });

  const pong = await waitReady();
  assert.equal(pong[0], 'ping');
  assert.equal(pong[1], '1');
  assert.match(pong[2], /^v\d+\.\d+\.\d+/);
  assert.equal(Number(pong[3]), daemon.pid);

  if (!windows) {
    // Only the owner may use the socket.
    assert.equal(statSync(join(root, 'run')).mode & 0o777, 0o700);
    assert.equal(statSync(pipeName).mode & 0o077, 0);
  }

  // A second daemon targeting the same pipe exits 0 without disrupting the owner.
  const dup = spawn(binary, ['--pipe', pipeName, '-t', '1'], { env, stdio: 'ignore' });
  const [dupCode] = await once(dup, 'exit');
  assert.equal(dupCode, 0, log);

  // Concurrent queries all succeed.
  const results = await Promise.all(
    Array.from({ length: 12 }, (_, i) => sendPipe(`c${i}\x1f${repo}\x1f0\x1fp\x1e`))
  );
  results.forEach((rec, i) => {
    assert.equal(rec[0], `c${i}`);
    assert.equal(rec[1], '1');
    assert.equal(rec[4], 'main');
    assert.equal(rec[29], '?? f.txt');
  });

  // Persistent connection handles multiple sequential requests.
  const persistent = await new Promise((resolvePromise, reject) => {
    const sock = createConnection(fullPipe);
    let buf = '';
    const replies = [];
    sock.on('connect', () => sock.write(`m1\x1f${repo}\x1e`));
    sock.on('data', chunk => {
      buf += chunk.toString('utf8');
      let end;
      while ((end = buf.indexOf('\x1e')) >= 0) {
        replies.push(buf.slice(0, end).split('\x1f'));
        buf = buf.slice(end + 1);
        if (replies.length === 1) sock.write(`m2\x1f${root}\x1e`);
        else { sock.end(); resolvePromise(replies); }
      }
    });
    sock.on('error', reject);
  });
  assert.equal(persistent[0][1], '1');
  assert.equal(persistent[1][1], '0');

  // Clean shutdown over the pipe.
  const exited = once(daemon, 'exit');
  const bye = await sendPipe('bye\x1f::shutdown\x1e');
  assert.deepEqual(bye, ['bye', '1']);
  const [exitCode] = await exited;
  assert.equal(exitCode, 0);

  if (!windows) {
    // The owner removes its socket, and a successor replaces one left by a killed owner.
    assert.equal(existsSync(pipeName), false);
    const first = spawn(binary, ['--pipe', pipeName, '-t', '1'], { env, stdio: 'ignore' });
    await waitReady();
    const killed = once(first, 'exit');
    first.kill('SIGKILL');
    await killed;
    assert.equal(existsSync(pipeName), true);
    const second = spawn(binary, ['--pipe', pipeName, '-t', '1'], { env, stdio: 'ignore' });
    const pong = await waitReady();
    assert.equal(Number(pong[3]), second.pid);
    const done = once(second, 'exit');
    await sendPipe('bye\x1f::shutdown\x1e');
    assert.equal((await done)[0], 0);
  }

  // Idle timeout exits automatically.
  const idlePipe = `${pipeName}-idle`;
  const idleDaemon = spawn(binary, ['--pipe', idlePipe, '--idle-seconds', '1', '-t', '1'],
    { env, stdio: 'ignore' });
  const [idleCode] = await once(idleDaemon, 'exit');
  assert.equal(idleCode, 0);
});

test('::git and ::eol control commands', { timeout: 240000 }, async (t) => {
  const root = mkdtempSync(join(tmpdir(), 'gitstatus-ctrl-'));
  const env = { ...process.env, HOME: root, USERPROFILE: root, XDG_CONFIG_HOME: root,
    GIT_CONFIG_NOSYSTEM: '1', GIT_ALLOW_PROTOCOL: 'file', LC_ALL: 'C',
    GIT_AUTHOR_NAME: 'Test', GIT_AUTHOR_EMAIL: 'test@example.com',
    GIT_COMMITTER_NAME: 'Test', GIT_COMMITTER_EMAIL: 'test@example.com' };
  for (const key of ['GIT_DIR', 'GIT_WORK_TREE', 'GIT_INDEX_FILE', 'GIT_COMMON_DIR', 'GIT_CONFIG_GLOBAL']) delete env[key];
  if (windows) {
    Object.assign(env, { HOMEDRIVE: root.slice(0, 2), HOMEPATH: root.slice(2), APPDATA: root, LOCALAPPDATA: root });
  }
  const git = (dir, ...args) => execFileSync('git', ['-C', dir, ...args],
    { env, encoding: 'utf8', stdio: ['ignore', 'pipe', 'pipe'] }).replaceAll('\r\n', '\n');
  const gitRaw = (dir, ...args) => execFileSync('git', ['-C', dir, ...args],
    { env, stdio: ['ignore', 'pipe', 'pipe'] });

  const pipeName = windows ? `gitstatusd-ctrl-${process.pid}-${randomBytes(4).toString('hex')}` : join(root, 'ctrl.sock');
  const fullPipe = windows ? `\\\\.\\pipe\\${pipeName}` : pipeName;
  const sendRaw = (payload) => new Promise((resolvePromise, reject) => {
    const sock = createConnection(fullPipe);
    const chunks = [];
    sock.on('connect', () => sock.write(payload));
    sock.on('data', chunk => {
      chunks.push(chunk);
      if (chunk.length > 0 && chunk[chunk.length - 1] === 0x1e) {
        sock.end();
        const buf = Buffer.concat(chunks);
        resolvePromise(buf.subarray(0, buf.length - 1));
      }
    });
    sock.on('error', reject);
  });

  const daemon = spawn(binary, ['--pipe', pipeName, '-t', '4', '-s', '-1', '-u', '-1', '-c', '-1', '-d', '-1'],
    { env, stdio: ['ignore', 'ignore', 'ignore'] });
  t.after(async () => {
    if (daemon.exitCode === null) {
      try { await sendRaw('bye\x1f::shutdown\x1e'); } catch {}
      if (daemon.exitCode === null) daemon.kill();
    }
    rmSync(root, { recursive: true, force: true });
  });

  const deadline = Date.now() + 5000;
  let pong;
  while (Date.now() < deadline) {
    try { pong = (await sendRaw('p\x1f::ping\x1e')).toString('utf8').split('\x1f'); break; }
    catch { await new Promise(r => setTimeout(r, 15)); }
  }
  assert.ok(pong && pong[1] === '1');
  assert.equal(pong[2], execFileSync(binary, ['--version'], { encoding: 'utf8' }).trim());

  const queryGit = async (cwd, flags, ...args) => {
    const raw = await sendRaw(['g', '::git', cwd, flags, ...args].join('\x1f') + '\x1e');
    const first = raw.indexOf(0x1f);
    const second = raw.indexOf(0x1f, first + 1);
    if (second === -1) return { kind: raw.subarray(first + 1).toString('utf8') };
    const kind = raw.subarray(first + 1, second).toString('utf8');
    if (kind === 'D') {
      const third = raw.indexOf(0x1f, second + 1);
      return {
        kind,
        code: Number(raw.subarray(second + 1, third).toString('utf8')),
        body: raw.subarray(third + 1),
      };
    }
    return { kind, fields: raw.subarray(second + 1).toString('utf8').split('\x1f') };
  };

  const queryEol = async (cwd, flags, ...paths) => {
    const parts = (await sendRaw(['e', '::eol', cwd, flags, ...paths].join('\x1f') + '\x1e')).toString('utf8').split('\x1f');
    assert.equal(parts[0], 'e');
    return { ok: parts[1] === '1', codes: parts.slice(2) };
  };

  // Set up a repo with nested submodules and a sibling sorting between parent and child.
  for (const name of ['leaf', 'sub', 'repo']) {
    mkdirSync(join(root, name));
    git(join(root, name), 'init', '-q', '-b', 'main');
    writeFileSync(join(root, name, 'f.txt'), `${name}\n`);
    git(join(root, name), 'add', '.');
    git(join(root, name), 'commit', '-qm', `init ${name}`);
    git(join(root, name), 'tag', '-am', 'v1', 'v1');
  }
  const subDir = join(root, 'sub');
  git(subDir, 'submodule', '--quiet', 'add', join(root, 'leaf'), 'inner');
  git(subDir, 'commit', '-qm', 'add inner');
  const repo = join(root, 'repo');
  git(repo, 'submodule', '--quiet', 'add', subDir, 'a');
  git(repo, 'submodule', '--quiet', 'add', join(root, 'leaf'), 'a-b');
  git(repo, 'submodule', '--quiet', 'update', '--init', '--recursive');
  git(repo, 'commit', '-qm', 'add subs');
  git(repo, 'branch', 'side');
  git(repo, 'tag', 'v2');
  writeFileSync(join(repo, 'f.txt'), 'stashed\n');
  git(repo, 'stash', 'push', '-m', 'saved');

  git(repo, 'update-ref', 'refs/remotes/origin/main', 'HEAD');
  git(repo, 'symbolic-ref', 'refs/remotes/origin/HEAD', 'refs/remotes/origin/main');
  git(repo, 'symbolic-ref', 'refs/remotes/gone/HEAD', 'refs/remotes/gone/main');
  git(repo, 'symbolic-ref', 'refs/heads/alias', 'refs/heads/side');

  // Direct read-only ::git commands match real git exactly.
  for (const args of [
    ['branch', '-a'],
    ['branch', '--all', '--list'],
    ['branch', '-r'],
    ['rev-parse', 'HEAD'],
    ['rev-parse', '--short', 'HEAD'],
    ['rev-parse', '--abbrev-ref', 'HEAD'],
    ['rev-parse', '--show-toplevel'],
    ['rev-parse', '--is-inside-work-tree'],
    ['branch'],
    ['branch', '--show-current'],
    ['tag'],
    ['stash', 'list'],
    ['log', '--oneline', '-2'],
    ['log', '--oneline', '--decorate', '-2'],
    ['log', '-1', '--format=%h %s'],
    ['log', '-2', '--pretty=format:%h %s'],
    ['status'],
    ['status', '-s'],
    ['status', '-sb'],
    ['status', '--porcelain'],
    ['status', '--porcelain=v2', '-b'],
    ['submodule', 'status'],
    ['submodule', 'status', '--recursive'],
    ['submodule', 'foreach', '--quiet', '--recursive', 'git rev-parse HEAD'],
    ['diff'],
    ['diff', '--cached'],
    ['diff', '--check'],
    ['diff', '--exit-code'],
    ['diff', '-U0', '-w'],
  ]) {
    const r = await queryGit(repo, 'ewpz', ...args);
    assert.equal(r.kind, 'D', `expected D for git ${args.join(' ')}`);
    assert.equal(r.code, 0);
    assert.equal(r.body.toString('utf8'), git(repo, ...args), `mismatch for git ${args.join(' ')}`);
  }

  // --porcelain=v2 uses cwd-relative unquoted paths without -z, and repo-root NUL paths with -z.
  mkdirSync(join(repo, 'sub dir'));
  writeFileSync(join(repo, 'u n.txt'), 'untracked\n');
  const v2Sub = await queryGit(join(repo, 'sub dir'), 'ewpz', 'status', '--porcelain=v2');
  assert.equal(v2Sub.kind, 'D');
  assert.equal(v2Sub.body.toString('utf8'), git(join(repo, 'sub dir'), 'status', '--porcelain=v2'));
  const v2SubZ = await queryGit(join(repo, 'sub dir'), 'ewpz', 'status', '--porcelain=v2', '-z');
  assert.equal(v2SubZ.kind, 'D');
  assert.deepEqual(v2SubZ.body, gitRaw(join(repo, 'sub dir'), 'status', '--porcelain=v2', '-z'));
  rmSync(join(repo, 'u n.txt'));
  rmSync(join(repo, 'sub dir'), { recursive: true, force: true });

  // Branch colors, and names that Git prints in a longer form because they are ambiguous.
  for (const args of [[], ['-a'], ['-r']]) {
    const r = await queryGit(repo, 'tewp', 'branch', ...args);
    assert.equal(r.kind, 'D');
    assert.equal(r.body.toString('utf8'), git(repo, '-c', 'color.branch=always', 'branch', ...args));
  }
  // Branches of other worktrees, also seen from a linked worktree.
  const linked = join(root, 'linked');
  git(repo, 'worktree', 'add', '-q', '-b', 'other-tree', linked);
  git(repo, 'worktree', 'add', '-q', '--detach', join(root, 'linked-detached'));
  for (const dir of [repo, linked]) {
    for (const args of [[], ['-a'], ['-r']]) {
      const r = await queryGit(dir, 'tewp', 'branch', ...args);
      assert.equal(r.kind, 'D');
      assert.equal(r.body.toString('utf8'), git(dir, '-c', 'color.branch=always', 'branch', ...args));
    }
  }
  for (const dir of [linked, join(root, 'linked-detached')]) rmSync(dir, { recursive: true });
  git(repo, 'worktree', 'prune');
  git(repo, 'tag', 'origin/main');
  assert.equal((await queryGit(repo, 'ewp', 'branch', '-a')).kind, 'F');
  git(repo, 'tag', '-d', 'origin/main');

  // --porcelain=v2 with changed files, submodules and an unborn branch.
  const v2Repo = join(root, 'v2');
  git(root, 'clone', '-q', '--recurse-submodules', repo, v2Repo);
  const checkV2 = async (expected) => {
    for (const args of [[], ['-b'], ['-z'], ['-uno']]) {
      for (const dir of [v2Repo, join(v2Repo, 'dir')]) {
        const r = await queryGit(dir, 'ewpz', 'status', '--porcelain=v2', ...args);
        assert.equal(r.kind, 'D', `status --porcelain=v2 ${args.join(' ')}`);
        assert.deepEqual(r.body.toString('utf8'), gitRaw(dir, 'status', '--porcelain=v2', ...args).toString('utf8'));
      }
    }
    const lines = git(v2Repo, 'status', '--porcelain=v2').split('\n').filter(l => l.startsWith('1 '));
    assert.deepEqual(lines.map(l => `${l.split(' ')[1]} ${l.split(' ')[2]}`), expected);
  };
  mkdirSync(join(v2Repo, 'dir'));
  for (const name of ['both', 'del', 'gone', 'mode', 'staged']) writeFileSync(join(v2Repo, 'dir', name), `${name}\n`);
  git(v2Repo, 'add', '.');
  await checkV2(Array(5).fill('A. N...'));
  git(v2Repo, 'commit', '-qm', 'files');
  for (const name of ['both', 'staged']) writeFileSync(join(v2Repo, 'dir', name), 'changed\n');
  git(v2Repo, 'add', '.');
  git(v2Repo, 'update-index', '--chmod=+x', 'dir/mode');
  if (!windows) execFileSync('chmod', ['+x', join(v2Repo, 'dir', 'mode')]);
  writeFileSync(join(v2Repo, 'dir', 'both'), 'again\n');
  writeFileSync(join(v2Repo, 'with space'), 'new\n');
  git(v2Repo, 'rm', '-q', 'dir/del');
  rmSync(join(v2Repo, 'dir', 'gone'));
  writeFileSync(join(v2Repo, 'a', 'inner', 'f.txt'), 'changed\n');
  writeFileSync(join(v2Repo, 'a-b', 'new'), 'new\n');
  await checkV2(['.M S.M.', '.M S..U', 'MM N...', 'D. N...', '.D N...', 'M. N...', 'M. N...']);
  git(join(v2Repo, 'a-b'), 'commit', '-q', '--allow-empty', '-m', 'moved');
  await checkV2(['.M S.M.', '.M SC.U', 'MM N...', 'D. N...', '.D N...', 'M. N...', 'M. N...']);
  git(v2Repo, 'add', 'a-b');
  await checkV2(['.M S.M.', 'MM S..U', 'MM N...', 'D. N...', '.D N...', 'M. N...', 'M. N...']);
  if (!windows) {
    git(v2Repo, 'reset', '-q', '--hard');
    rmSync(join(v2Repo, 'dir', 'both'));
    symlinkSync('staged', join(v2Repo, 'dir', 'both'));
    execFileSync('chmod', ['+x', join(v2Repo, 'dir', 'gone')]);
    await checkV2(['.M S.M.', '.M SC.U', '.T N...', '.M N...']);
  }
  git(v2Repo, 'checkout', '-qf', '--orphan', 'unborn');
  for (const args of [['branch'], ['branch', '-a']]) {
    const r = await queryGit(v2Repo, 'ewp', ...args);
    assert.equal(r.kind, 'D');
    assert.equal(r.body.toString('utf8'), git(v2Repo, ...args));
  }

  // Commits with every kind of change, for diff, show and ls-files.
  const hist = join(root, 'hist');
  git(root, 'clone', '-q', '--recurse-submodules', repo, hist);
  const numbers = (n, change = () => false) =>
    Array.from({ length: n }, (_, i) => `${change(i) ? 'changed' : 'line'} ${i}\n`).join('');
  const long = `${'deep/'.repeat(14)}a-rather-long-file-name.txt`;
  mkdirSync(join(hist, 'deep/'.repeat(14)), { recursive: true });
  mkdirSync(join(hist, 'Dir'));
  const commits = [];
  const commit = (message, files) => {
    for (const [name, text] of Object.entries(files)) {
      if (text === null) rmSync(join(hist, name));
      else writeFileSync(join(hist, name), text);
    }
    git(hist, 'add', '-A');
    git(hist, 'commit', '-qm', message);
    commits.push(git(hist, 'rev-parse', 'HEAD').trim());
  };
  const heading = `void ${'x'.repeat(72)}(int a, int b)\n`; // Git cuts this after a space.
  commit('base', { [long]: numbers(200), 'Dir/Upper.txt': 'a\n', 'a b.txt': 'one\n', 'bin': Buffer.from([0, 1, 2]),
    'code.c': heading + numbers(40), 'lower.txt': 'no newline', 'gone.txt': numbers(50) });
  commit('many changes\n\nBody with two lines,\nlike this one.\n\n\tnot indented',
    { [long]: numbers(200, i => i % 2), 'a b.txt': 'two\n', 'bin': Buffer.alloc(3000), 'lower.txt': 'newline\n' });
  commit('Second subject line\ncontinues here\n\nBody.  \n\nEnd.', { 'code.c': heading + numbers(40, i => i === 30) + '\n\tindented\n  spaces\nend\n' });
  commit('delete', { 'gone.txt': null, 'Dir/Upper.txt': 'a\nb\n' });
  git(join(hist, 'a-b'), 'commit', '-q', '--allow-empty', '-m', 'moved');
  commit('submodule', {});
  git(hist, 'branch', 'topic', commits[1]);
  git(hist, 'tag', '-am', 'annotated', 'annotated', commits[2]);
  const [base, , third, fourth, last] = commits;
  const checkHist = async (kind, args, dir = hist) => {
    const r = await queryGit(dir, 'ewpzc', ...args);
    if (kind === 'F') assert.notEqual(r.kind, 'D', `git ${args.join(' ')}`); // Git prints the output.
    else assert.equal(r.kind, kind, `git ${args.join(' ')}`);
    if (kind === 'D') assert.deepEqual(r.body.toString('utf8'), gitRaw(dir, ...args).toString('utf8'), `git ${args.join(' ')}`);
  };
  for (const mode of [[], ['--stat'], ['--numstat'], ['--shortstat'], ['--name-only'], ['--name-status'], ['-w'], ['-U1'],
    ['--no-renames'], ['--color=always', '--stat']]) {
    await checkHist('D', ['diff', ...mode, 'HEAD~3', 'HEAD']);
    await checkHist('D', ['diff', ...mode, `${third.slice(0, 8)}..${last}`]);
  }
  for (const args of [[`${base}...topic`, '--stat'], ['topic..', '--stat'], ['HEAD^^1~1', '@', '--name-only'], ['annotated', 'main', '--stat'],
    [last, last], [fourth, last, '--', 'Dir'], [base, last, '--stat', '--', 'deep', 'a b.txt'], [base, last, '--name-only', 'Dir/Upper.txt'],
    ['--color=always', third, last]]) {
    await checkHist('D', ['diff', ...args]);
  }
  await checkHist('D', ['diff', base, last, '--stat', '--', '.'], join(hist, 'Dir'));
  // Git decides about other forms. Binary patches, hunks without context and trailing blanks differ.
  for (const args of [[base, last], ['-U0', base, last, '--', 'code.c'], ['nope', last], [base, last, 'nope'], [base, last, '--check'],
    ['HEAD@{1}', 'HEAD', '--raw'], [base, third, last]]) {
    await checkHist('F', ['diff', ...args]);
  }
  assert.equal((await queryGit(hist, 'ewpz', 'diff', '--stat', base, last)).kind, 'F'); // The width is unknown.
  assert.equal((await queryGit(hist, 'tewpz', 'diff', base, last)).kind, 'F'); // Git starts a pager.
  git(hist, 'tag', 'topic');
  await checkHist('F', ['diff', 'topic', 'HEAD']); // Git warns that the name is ambiguous.
  git(hist, 'tag', '-d', 'topic');
  git(hist, 'replace', fourth, third);
  await checkHist('F', ['diff', fourth, last]);
  git(hist, 'replace', '-d', fourth);
  git(hist, 'config', 'submodule.a-b.ignore', 'all');
  await checkHist('F', ['diff', fourth, last]);
  git(hist, 'config', '--unset', 'submodule.a-b.ignore');
  // Renames, also of files that changed, unless the sizes rule them out.
  git(hist, 'checkout', '-q', '-b', 'renames');
  commit('rename', { 'code.c': null, 'renamed.c': heading + numbers(41) });
  await checkHist('F', ['diff', '--stat', 'HEAD~1', 'HEAD']);
  await checkHist('D', ['diff', '--stat', '--no-renames', 'HEAD~1', 'HEAD']);
  commit('unrelated', { 'renamed.c': null, 'small.c': 'x\n' });
  await checkHist('D', ['diff', '--stat', 'HEAD~1', 'HEAD']);
  // The file that matches can come first or last, and only some paths can count.
  commit('mixed', { 'small.c': null, 'a.c': numbers(900), 'z.c': 'y\n', 'code.c': numbers(40) });
  await checkHist('F', ['diff', '--name-only', 'HEAD~1', 'HEAD']);
  await checkHist('D', ['diff', '--name-only', 'HEAD~1', 'HEAD', '--', 'a.c', 'small.c']);
  commit('mixed back', { 'small.c': 'x\n', 'a.c': null, 'z.c': null, 'code.c': numbers(41) });
  await checkHist('F', ['show', '--oneline']);
  // Without a width, --stat is only known to match if all lines are short.
  for (const [kind, files] of [['D', ['code.c']], ['F', ['deep']]]) {
    const args = ['diff', '--stat', commits[0], commits[1], '--', ...files];
    if (kind === 'D') args.splice(2, 2, 'HEAD~1', 'HEAD');
    const r = await queryGit(hist, 'ewpz', ...args);
    assert.equal(r.kind, kind);
    if (kind === 'D') assert.equal(r.body.toString('utf8'), gitRaw(hist, ...args).toString('utf8'));
  }
  // Only lists can have more than 300 files.
  const many = (n, text) => Object.fromEntries(Array.from({ length: n }, (_, i) => [`many-${i}`, text]));
  commit('300 files', many(300, 'a\n'));
  await checkHist('D', ['diff', '--stat', 'HEAD~1', 'HEAD']);
  commit('301 files', many(301, 'b\n'));
  await checkHist('F', ['diff', '--stat', 'HEAD~1', 'HEAD']);
  await checkHist('D', ['diff', '--name-only', 'HEAD~1', 'HEAD']);
  // Elsewhere than on Windows, Git lists many files faster than a shell reads them from the daemon.
  const blob = git(hist, 'rev-parse', 'HEAD:code.c').trim();
  const info = Array.from({ length: 6000 }, (_, i) => `100644 ${blob}\t${i < 5000 ? 'most' : 'some'}/${i}\n`);
  execFileSync('git', ['update-index', '--index-info'], { cwd: hist, env, input: info.join('') });
  await checkHist(process.platform === 'win32' ? 'D' : 'F', ['ls-files']);
  await checkHist('D', ['ls-files', 'most']);
  await checkHist('D', ['ls-files', 'some']);
  git(hist, 'reset', '-q');
  // Abbreviations follow the number of packed objects when packs come and go.
  const packDir = join(hist, '.git', 'objects', 'pack');
  const pack = join(packDir, `pack-${'1'.repeat(40)}.pack`);
  mkdirSync(packDir, { recursive: true });
  const abbrev = async () => (await queryGit(hist, 'ewpz', 'show', '-s', '--format=%h')).body.toString('utf8').trim().length;
  assert.equal(await abbrev(), 7);
  writeFileSync(pack, Buffer.from('PACK\0\0\0\x02\0\x10\0\0', 'latin1')); // 2^20 objects
  for (let i = 0; i < 2; ++i) assert.equal(await abbrev(), 11);
  rmSync(pack);
  assert.equal(await abbrev(), 7);
  // They include packs of alternates: nested, relative, listed twice, in a cycle or missing.
  const store = join(root, 'alternates');
  const alternates = (dir, ...lines) => {
    mkdirSync(join(dir, 'info'), { recursive: true });
    writeFileSync(join(dir, 'info', 'alternates'), lines.join('\n') + '\n');
  };
  const objects = join(hist, '.git', 'objects');
  const [near, far] = ['near', 'far'].map(name => join(store, name));
  for (const dir of [near, far]) mkdirSync(join(dir, 'pack'), { recursive: true });
  alternates(objects, '# comment', near, near, join(store, 'missing'));
  alternates(near, '../far', objects);
  assert.equal(await abbrev(), 7);
  // 2^20 - 1 objects: counting either directory twice would add a digit.
  writeFileSync(join(far, 'pack', `pack-${'2'.repeat(40)}.pack`), Buffer.from('PACK\0\0\0\x02\0\x0f\xff\xff', 'latin1'));
  for (let i = 0; i < 2; ++i) assert.equal(await abbrev(), 10);
  writeFileSync(join(near, 'pack', `pack-${'3'.repeat(40)}.pack`), Buffer.from('PACK\0\0\0\x02\0\0\0\x01', 'latin1'));
  assert.equal(await abbrev(), 11);
  rmSync(join(objects, 'info', 'alternates'));
  assert.equal(await abbrev(), 7);
  git(hist, 'checkout', '-q', 'main');

  for (const mode of [[], ['-s'], ['--stat'], ['--numstat'], ['--name-only'], ['--name-status'], ['-p']]) {
    for (const format of [[], ['--oneline'], ['--format=%h %s'], ['--format=%H%n%an <%ae> %ad%n%cn %ce %ct %cs %ci%n%T %%'],
      ['--format='], ['--pretty=tformat:%B'], ['--date=short'], ['--date=iso']]) {
      const binaryPatch = !mode.length || mode[0] === '-p';
      for (const rev of ['HEAD', third, binaryPatch ? fourth : base.slice(0, 8)]) await checkHist('D', ['show', ...mode, ...format, rev]);
    }
  }
  for (const args of [[], ['HEAD~1', '--', 'Dir'], ['--stat', fourth, '--', 'Dir', 'gone.txt'], ['HEAD:code.c'], [`${base}:lower.txt`],
    ['HEAD~1:a b.txt', 'main:Dir/Upper.txt'], ['annotated:code.c'], ['--no-color', '--no-ext-diff', last]]) {
    await checkHist('D', ['show', ...args]);
  }
  await checkHist('D', ['show', 'HEAD:Dir/Upper.txt'], join(hist, 'Dir'));
  for (const args of [[commits[1]], ['annotated'], ['HEAD:'], ['HEAD:Dir'], ['HEAD:nope'], ['HEAD:dir/Upper.txt'], ['HEAD:./code.c'], ['HEAD:bin'],
    [':code.c'], ['HEAD', '--', 'code.c'], ['--format=format:%h'], ['--format=fuller'], ['--format=%h %G?'], ['HEAD', 'HEAD~1'],
    ['--stat', '--name-only']]) {
    await checkHist('F', ['show', ...args]); // Also the first: a tab in the message, and a binary patch.
  }
  assert.equal((await queryGit(hist, 'tewpz', 'show', 'HEAD:code.c')).kind, 'F');
  git(hist, 'notes', 'add', '-m', 'note');
  await checkHist('F', ['show', '-s']);
  git(hist, 'notes', 'remove');
  git(hist, 'update-ref', '-d', 'refs/notes/commits');
  writeFileSync(join(hist, '.mailmap'), 'Other <other@example.com> <test@example.com>\n');
  await checkHist('F', ['show', '-s']);
  await checkHist('D', ['show', '-s', '--format=%an']);
  rmSync(join(hist, '.mailmap'));
  for (const [key, value] of [['log.date', 'iso'], ['format.pretty', 'oneline'], ['log.showSignature', 'true'], ['color.ui', 'always']]) {
    git(hist, 'config', key, value);
    await checkHist('F', ['show', '-s']);
    git(hist, 'config', '--unset', key);
  }
  writeFileSync(join(hist, '.gitattributes'), '*.c diff=upper\n');
  await checkHist('D', ['show', 'HEAD:code.c']);
  git(hist, 'config', 'diff.upper.textconv', 'tr a-z A-Z <');
  await checkHist('F', ['show', 'HEAD:code.c']);
  git(hist, 'config', '--unset', 'diff.upper.textconv');
  rmSync(join(hist, '.gitattributes'));
  git(hist, 'merge', '-q', '--no-ff', '-m', 'merge', 'renames');
  await checkHist('F', ['show']);
  await checkHist('F', ['show', '-s']);
  await checkHist('D', ['show', '-s', '--oneline']);
  git(hist, 'reset', '-q', '--hard', last);

  for (const dir of [hist, join(hist, 'Dir'), join(hist, 'deep/deep')]) {
    for (const args of [[], ['-s'], ['-z'], ['-z', '--stage'], ['--cached', '.'], ['*.txt'], ['--', '*pper.tx?'], ['deep/*'], ['nope'],
      ['Dir/'], ['*b', 'code.c'], ['--error-unmatch', '*.txt']]) {
      await checkHist('D', ['ls-files', ...args], dir);
    }
  }
  await checkHist('D', ['ls-files', '../code.c', '../a'], join(hist, 'Dir'));
  for (const args of [['-o'], ['-m'], ['--eol'], ['[a-c]*'], [':!a'], ['code.c/'], ['--recurse-submodules'], ['../outside']]) {
    await checkHist('F', ['ls-files', ...args]);
  }
  for (const args of [['--error-unmatch', 'nope'], ['--error-unmatch', 'code.c', '*.nope']]) await checkHist('F', ['ls-files', ...args]);
  // The listing follows changes of the index.
  writeFileSync(join(hist, 'Added'), 'new\n');
  await checkHist('D', ['ls-files']);
  git(hist, 'add', 'Added');
  await checkHist('D', ['ls-files', '-s']);
  writeFileSync(join(hist, 'ü'), 'new\n');
  git(hist, 'add', 'ü');
  await checkHist('F', ['ls-files']);
  git(hist, 'reset', '-q', '--hard');

  writeFileSync(join(hist, 'new file'), 'new\n');
  git(hist, 'add', '-N', 'new file');
  for (const mode of [[], ['--stat'], ['--name-status']]) await checkHist('D', ['diff', ...mode]);
  git(hist, 'reset', '-q', '--hard');

  // -z requires the `z` flag; without it, fall back / rewrite clean submodules.
  const zDirect = await queryGit(repo, 'ewpz', 'status', '--porcelain', '-z');
  assert.equal(zDirect.kind, 'D');
  assert.deepEqual(zDirect.body, gitRaw(repo, 'status', '--porcelain', '-z'));
  const zNoFlag = await queryGit(repo, 'ewp', 'status', '--porcelain', '-z');
  assert.equal(zNoFlag.kind, 'R');
  assert.ok(zNoFlag.fields.includes('submodule.a.ignore=dirty'));

  // Dirty file -> diff / --stat / --numstat / --shortstat / --name-status / pathspec direct;
  // unsupported format (--raw) narrowed, add -u narrowed, foreach -j -> E.
  writeFileSync(join(repo, 'f.txt'), 'changed\n');
  for (const args of [
    ['diff'],
    ['diff', '--color=always'],
    ['diff', '-U1'],
    ['diff', '--stat'],
    ['diff', '--numstat'],
    ['diff', '--shortstat'],
    ['diff', '--name-status'],
    ['diff', 'f.txt'],
    ['diff', '--', 'f.txt'],
  ]) {
    const r = await queryGit(repo, 'ewp', ...args);
    assert.equal(r.kind, 'D', `expected D for git ${args.join(' ')}`);
    assert.equal(r.body.toString('utf8'), git(repo, ...args), `mismatch for git ${args.join(' ')}`);
  }
  const diffRaw = await queryGit(repo, 'ewp', 'diff', '--raw');
  assert.equal(diffRaw.kind, 'R');
  assert.deepEqual(diffRaw.fields, ['--literal-pathspecs', 'diff', '--raw', '--ignore-submodules=dirty', '--', 'f.txt']);
  // Dirty submodule content -> direct patch, --stat, --numstat, --shortstat.
  writeFileSync(join(repo, 'a', 'f.txt'), 'sub-dirty\n');
  for (const args of [['diff'], ['diff', '--stat'], ['diff', '--numstat'], ['diff', '--shortstat']]) {
    const r = await queryGit(repo, 'ewp', ...args);
    assert.equal(r.kind, 'D', `expected D (dirty sub) for git ${args.join(' ')}`);
    assert.equal(r.body.toString('utf8'), git(repo, ...args), `mismatch (dirty sub) for git ${args.join(' ')}`);
  }
  git(join(repo, 'a'), 'checkout', '--', 'f.txt');
  const addU = await queryGit(repo, 'ewp', 'add', '-u');
  assert.equal(addU.kind, 'R');
  assert.deepEqual(addU.fields, ['--literal-pathspecs', 'add', '-u', '--', 'f.txt']);
  const fe = await queryGit(repo, 'ewp', 'submodule', 'foreach', '-j', '4', '--recursive', 'echo hi');
  assert.equal(fe.kind, 'E');
  assert.equal(fe.fields[0], '4');
  assert.deepEqual(fe.fields.slice(3).map(e => e.split('\x1d')[1]), ['a', 'a/inner', 'a-b']);

  // Non-plain config falls back / rewrites cleanly instead of answering directly.
  git(repo, 'config', 'status.short', 'true');
  assert.notEqual((await queryGit(repo, 'ewp', 'status')).kind, 'D');
  git(repo, 'config', '--unset', 'status.short');

  // Tag with same name as branch falls back on rev-parse --abbrev-ref HEAD.
  git(repo, 'tag', 'main');
  assert.equal((await queryGit(repo, 'ewp', 'rev-parse', '--abbrev-ref', 'HEAD')).kind, 'F');
  git(repo, 'tag', '-d', 'main');

  // ::eol tests: attributes, live config invalidation, macros, index fallback, split-index, non-repo.
  const eolRepo = join(root, 'eol');
  mkdirSync(eolRepo);
  git(eolRepo, 'init', '-q', '-b', 'main');
  git(eolRepo, 'config', 'core.autocrlf', 'true');
  git(eolRepo, 'config', 'core.ignorecase', 'true');
  writeFileSync(join(eolRepo, '.gitattributes'),
    '[attr]unix text eol=lf\n*.sh unix\n*.raw -text\n*.UPPER text eol=lf\n*.ae text=auto eol=lf\n*.lc crlf=input\n');
  let e = await queryEol(eolRepo, 'S', 'a.sh', 'a.raw', 'a.txt', 'a.upper', 'a.ae', 'a.lc');
  assert.equal(e.ok, true);
  assert.deepEqual(e.codes, ['l', 'n', 'C', 'l', 'L', 'l']);

  // Live core.ignorecase flip flushes libgit2's configmap and attr caches.
  git(eolRepo, 'config', 'core.ignorecase', 'false');
  e = await queryEol(eolRepo, 'S', 'a.upper', 'a.UPPER');
  assert.deepEqual(e.codes, ['C', 'l']);

  // Staged .gitattributes deleted from disk is read from index; working-tree edits return '?'.
  git(eolRepo, 'add', '.gitattributes');
  writeFileSync(join(eolRepo, '.gitattributes'), '*.sh text eol=crlf\n');
  e = await queryEol(eolRepo, 'S', 'a.sh');
  assert.deepEqual(e.codes, ['?']);
  rmSync(join(eolRepo, '.gitattributes'));
  e = await queryEol(eolRepo, 'S', 'a.sh');
  assert.deepEqual(e.codes, ['l']);
  git(eolRepo, 'rm', '-q', '--cached', '.gitattributes');
  e = await queryEol(eolRepo, 'S', 'a.sh');
  assert.deepEqual(e.codes, ['C']);

  // Split-index with missing on-disk .gitattributes returns '?' so the client delegates to Git.
  writeFileSync(join(eolRepo, '.git', 'sharedindex.dummy'), '');
  e = await queryEol(eolRepo, 'S', 'a.sh');
  assert.deepEqual(e.codes, ['?']);
  rmSync(join(eolRepo, '.git', 'sharedindex.dummy'));

  // Non-repo returns ok=false.
  const nonRepo = await queryEol(root, 'S', 'a.txt');
  assert.equal(nonRepo.ok, false);

  // Scoped GetIndexStats (`diff --cached` / `diff` / `status -uno`) and POSIX fsmonitor--daemon cache.
  const fsmRepo = join(root, 'fsm');
  mkdirSync(join(fsmRepo, 'a', 'b'), { recursive: true });
  git(fsmRepo, 'init', '-q', '-b', 'main');
  writeFileSync(join(fsmRepo, 'root.txt'), 'root\n');
  writeFileSync(join(fsmRepo, 'a', 'b', 'f1.txt'), 'one\n');
  git(fsmRepo, 'add', '.');
  git(fsmRepo, 'commit', '-qm', 'init');
  if (!windows) {
    git(fsmRepo, 'config', 'core.fsmonitor', 'true');
    git(fsmRepo, 'fsmonitor--daemon', 'start');
  }
  try {
    const checkDirect = async (...args) => {
      const r = await queryGit(fsmRepo, 'ewp', ...args);
      assert.equal(r.kind, 'D', `expected D for git ${args.join(' ')}`);
      assert.equal(r.body.toString('utf8'), git(fsmRepo, ...args), `mismatch for git ${args.join(' ')}`);
    };

    // Start with `diff` (include_untracked=false), then `status` (include_untracked=true), then `diff --cached`.
    await checkDirect('diff');
    await checkDirect('status', '-s');
    await checkDirect('diff', '--cached');

    // Modify a tracked file and stage another: `diff --cached` skips worktree scan yet reports staged changes.
    writeFileSync(join(fsmRepo, 'root.txt'), 'staged\n');
    git(fsmRepo, 'add', 'root.txt');
    writeFileSync(join(fsmRepo, 'a', 'b', 'f1.txt'), 'dirty\n');
    await checkDirect('diff', '--cached', '--name-status');
    await checkDirect('diff', '--name-status');
    await checkDirect('status', '-uno', '-s');
    await checkDirect('status', '-s');

    // Untracked files in both tracked and new nested dirs; alternating diff and status preserves untracked cache.
    writeFileSync(join(fsmRepo, 'a', 'u1.txt'), 'u1\n');
    mkdirSync(join(fsmRepo, 'a', 'newdir'));
    writeFileSync(join(fsmRepo, 'a', 'newdir', 'u2.txt'), 'u2\n');
    await checkDirect('diff', '--name-status');
    await checkDirect('status', '-s');
    await checkDirect('diff', '--cached', '--name-status');

    // Renaming a tracked directory marks its entire subtree and parent dir changed.
    renameSync(join(fsmRepo, 'a', 'b'), join(fsmRepo, 'a', 'b_moved'));
    await checkDirect('status', '-s');
    await checkDirect('diff', '--name-status');

    // Stopping fsmonitor--daemon falls back seamlessly to standard scanning.
    if (!windows) {
      git(fsmRepo, 'fsmonitor--daemon', 'stop');
      rmSync(join(fsmRepo, 'a', 'u1.txt'));
      await checkDirect('status', '-s');
      await checkDirect('diff', '--name-status');
    }

    // Direct diff edge cases: empty staged file, no-newline-at-EOF, -w empty diff, skip-worktree status, detached tag branch.
    renameSync(join(fsmRepo, 'a', 'b_moved'), join(fsmRepo, 'a', 'b'));
    git(fsmRepo, 'reset', '--hard', '-q');
    rmSync(join(fsmRepo, 'a', 'newdir'), { recursive: true, force: true });
    rmSync(join(fsmRepo, 'a', 'u1.txt'), { force: true });
    writeFileSync(join(fsmRepo, 'empty.txt'), '');
    git(fsmRepo, 'add', 'empty.txt');
    await checkDirect('diff', '--cached');
    await checkDirect('diff', '--cached', '--stat');
    await checkDirect('diff', '--cached', '--numstat');
    await checkDirect('diff', '--cached', '--shortstat');
    git(fsmRepo, 'reset', '-q', 'empty.txt');
    rmSync(join(fsmRepo, 'empty.txt'));
    writeFileSync(join(fsmRepo, 'root.txt'), 'root', 'utf8'); // no trailing newline
    await checkDirect('diff');
    await checkDirect('diff', '--color=always');
    git(fsmRepo, 'checkout', '--', 'root.txt');
    git(fsmRepo, 'update-index', '--skip-worktree', 'root.txt');
    await checkDirect('status');
    git(fsmRepo, 'update-index', '--no-skip-worktree', 'root.txt');
    git(fsmRepo, 'tag', 'v1.0');
    git(fsmRepo, 'checkout', '-q', 'v1.0');
    await checkDirect('branch');
    await checkDirect('branch', '-a');
    git(fsmRepo, 'checkout', '-q', 'main');
  } finally {
    if (!windows) {
      try { git(fsmRepo, 'fsmonitor--daemon', 'stop'); } catch {}
    }
  }

  // On Windows NTFS, verify ChangeJournal steady-state reuse, diff --cached skipping Listing,
  // and directory cache reuse across `git add` index reloads.
  if (windows) {
    let logs = '';
    const infoDaemon = spawn(binary, ['-s', '-1', '-u', '-1', '-c', '-1', '-d', '-1', '-t', '4', '-v', 'INFO'], {
      stdio: ['pipe', 'pipe', 'pipe'],
      env,
    });
    infoDaemon.stderr.on('data', chunk => { logs += chunk.toString('utf8'); });
    let infoBuf = Buffer.alloc(0);
    const infoQuery = (id, ...args) => new Promise((res, rej) => {
      const onData = chunk => {
        infoBuf = Buffer.concat([infoBuf, chunk]);
        const idx = infoBuf.indexOf(0x1e);
        if (idx === -1) return;
        infoDaemon.stdout.off('data', onData);
        const rec = infoBuf.subarray(0, idx);
        infoBuf = infoBuf.subarray(idx + 1);
        res(rec.toString('utf8'));
      };
      infoDaemon.stdout.on('data', onData);
      infoDaemon.once('error', rej);
      infoDaemon.stdin.write([id, '::git', fsmRepo.replace(/\\/g, '/'), 'ewp', ...args].join('\x1f') + '\x1e');
    });
    try {
      await infoQuery('i1', 'status', '-s');
      logs = '';
      await infoQuery('i2', 'diff');
      assert.match(logs, /Listing 0 of \d+ directories/);
      logs = '';
      await infoQuery('i3', 'status', '-s');
      assert.match(logs, /Listing 0 of \d+ directories/);
      logs = '';
      await infoQuery('i4', 'diff', '--cached');
      assert.doesNotMatch(logs, /Listing \d+ of \d+ directories/);
      writeFileSync(join(fsmRepo, 'root.txt'), 'reloaded\n');
      git(fsmRepo, 'add', 'root.txt');
      logs = '';
      await infoQuery('i5', 'diff');
      assert.match(logs, /Reused \d+ of \d+ cached directory listings across index reload/);
      assert.match(logs, /Listing 1 of \d+ directories/);
    } finally {
      infoDaemon.stdin.end();
      await once(infoDaemon, 'exit');
    }
  }
});
