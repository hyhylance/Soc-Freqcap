// Run the actual inline page JS, supplying a small DOM and fake root bridges.
// node src/test_ui_parity.js [webroot/index.html]
const assert = require('node:assert/strict');
const fs = require('node:fs');
const path = require('node:path');
const vm = require('node:vm');
const html = fs.readFileSync(process.argv[2] || path.join(__dirname, '../webroot/index.html'), 'utf8');
const scripts = [...html.matchAll(/<script>([\s\S]*?)<\/script>/g)];
const ui = scripts.find(m => m[1].includes('function rawExec'))[1];
const hook = `window.testUI = {
  rawExec, findRoot, api, boot, refreshConf, commit, reconcileUncertain, stateInfo,
  applyScene, loadAllApps, loadApps, loadCat, applyMode, route, go, openAdv,
  renderMisc, exportConf, openSheet, store, appData, appScene, renderApps, refreshApps,
  pickBulkMode, getSceneBusy() { return sceneBusy; },
  sceneOf, renderStrength, setAppTab(tab) { appTab = tab; },
  applyStrength, flush, openCatEdit, importConf, catLine, boostStatus,
  saveSliders, stageSliders, stageCap, discardSliders, refreshPreset, bindEvents,
  limiterStatus, renderCapStrategy,
  setApi(f) { api = f; }, setDemo() { DEMO = true; },
  setRender(f) { renderAll = f; },
  get uncertain() { return uncertain; }
};`;

function context(extra = {}) {
  const nodes = {};
  function node(id = '') {
    const attrs = new Map(), classes = new Set(), listeners = {};
    return {
      id, hidden: true, style: { setProperty() {} }, children: [], listeners,
      classList: {
        add(c) { classes.add(c); }, remove(c) { classes.delete(c); },
        contains(c) { return classes.has(c); },
        toggle(c, on) { if (on ?? !classes.has(c)) classes.add(c); else classes.delete(c); }
      },
      setAttribute(k,v) { attrs.set(k, v); }, getAttribute(k) { return attrs.get(k); },
      get isConnected() { return !!this.parentNode; },
      get firstChild() { return this.children[0]; },
      addEventListener(k,f) { (listeners[k] ??= []).push(f); },
      appendChild(child) { child.parentNode = this; this.children.push(child); return child; },
      removeChild(child) { this.children.splice(this.children.indexOf(child), 1); child.parentNode = null; },
      querySelector() { return null; }, querySelectorAll(s) {
        const all = [];
        function visit(parent) {
          for (const child of parent.children) {
            if (s === 'input[type=range]' && child.tagName === 'INPUT' && child.type === 'range') all.push(child);
            visit(child);
          }
        }
        visit(this);
        return all;
      }
    };
  }
  const get = id => nodes[id] ??= node(id);
  get('p-home').classList.add('on');
  for (const id of ['p-tune','p-apps','p-me','p-monitor','p-misc','p-perf','p-adv']) get(id);
  const timers = new Map(); let ticks = 0;
  const dom = {
    body: node(), documentElement: node(), readyState: 'loading', hidden: false,
    createElement: tag => Object.assign(node(), { tagName: tag.toUpperCase() }),
    getElementById: get,
    querySelector(s) {
      if (s.startsWith('#') && !s.includes(' ')) return get(s.slice(1));
      if (s === '.page.on') return Object.values(nodes).find(n => n.id?.startsWith('p-') && n.classList.contains('on'));
      return null;
    },
    querySelectorAll(s) { return s === '.page' ? Object.values(nodes).filter(n => n.id?.startsWith('p-')) : []; },
    listeners: {}, addEventListener(k,f) { (this.listeners[k] ??= []).push(f); }
  };
  const bag = new Map();
  const s = {
    document: dom, console: { log() {}, warn() {} }, history: { pushState() {}, replaceState() {} },
    addEventListener() {}, removeEventListener() {}, scrollTo() {}, innerHeight: 760,
    URLSearchParams, URL, location: { search: '', href: '' },
    localStorage: { getItem: k => bag.get(k), setItem: (k,v) => bag.set(k,v), removeItem: k => bag.delete(k) },
    setTimeout(f, ms) { timers.set(++ticks, { f, ms }); return ticks; },
    clearTimeout(id) { timers.delete(id); }, setInterval() {}, clearInterval() {},
    ...extra
  };
  s.window = s;
  vm.runInNewContext(ui.replace(/\}\)\(\);\s*$/, hook+'\n})();'), s);
  return { s, get, timers, t: s.testUI };
}

const tick = () => new Promise(resolve => setImmediate(resolve));
const tests = [];
function test(name, fn) { tests.push([name, fn]); }

test('Game and sampler states distinguish actual handback, pause and missing samples', () => {
  const {t} = context();
  assert.match(t.stateInfo({state:'game',reason:'game',handoff_pending:'1'}).t, /正在交还/);
  assert.match(t.stateInfo({state:'game',reason:'game',handoff_pending:'0'}).t, /模块限制已交还/);
  assert.match(t.stateInfo({state:'game',reason:'game'}).t, /未确认/);
  assert.doesNotMatch(t.stateInfo({state:'game',reason:'game',screen:'off',handoff_pending:'0'}).t, /游戏中/);
  assert.match(t.stateInfo({state:'game',reason:'game',screen:'deep',handoff_pending:'1'}).t, /熄屏.*正在交还/);
  const c = {LIMITER:'1',LIMITER_SAMPLE:'3'};
  for (const [why, label] of [['charging','充电时暂停'],['smart','智能模式下暂停'],['screen-off','熄屏时暂停'],
    ['handback','系统接管期间暂停'],['dynamic','动态封顶运行中，辅助调速器暂停']])
    assert.equal(t.limiterStatus({alive:'1',lmwhy:why,lmsrc:'off'},c),label);
  assert.match(t.limiterStatus({alive:'1',lmwhy:'active',lmsrc:'no-data'},c), /未追加限频/);
  assert.match(t.limiterStatus({alive:'1',lmwhy:'active',lmsrc:'perf-fallback'},c), /最忙单核/);
});

test('Fixed-cap page explains grey controls and offers a working strategy switch', async () => {
  const {t,s} = context();
  t.store.ready = true;
  t.store.conf = {STRATEGY:'smart'};
  t.setRender(() => {});
  const writes = [];
  t.setApi((cmd,...args) => { if (cmd === 'conf_set_many') writes.push(args); return Promise.resolve(''); });
  const page = s.document.createElement('div');
  t.renderCapStrategy(page);
  function walk(n) { return [n].concat(n.children.flatMap(walk)); }
  const btn = walk(page).find(n => n.textContent === '切换到固定封顶');
  assert(btn);
  await btn.onclick();
  assert.deepEqual(writes,[['STRATEGY=cap']]);
});

test('GPU Boost reports the driver, absence, write failures and system handback separately', () => {
  const {t} = context();
  t.store.conf = {GPU_BOOST_OFF: '1', STRATEGY: 'cap'};
  for (const [gbo, src, label] of [
    ['active', 'ged', '已禁止（天玑）'], ['active', 'kgsl', '已禁止（高通）'],
    ['active', undefined, '已禁止'], ['unsupported', 'none', '未找到支持的抬频开关'],
    ['inaccessible', 'kgsl', '无法访问内核开关'], ['incompatible', 'ged', '内核开关格式不兼容'],
    ['ineffective', 'ged', '开关写入未生效'], ['external', 'kgsl', '系统已改回，模块不再干预'],
    ['paused', 'none', '已暂时交回系统'], ['restore-pending', 'none', '等待还原']
  ]) {
    t.store.status = {alive: '1', gbo, gbo_src: src};
    assert.equal(t.boostStatus(), label);
  }
  t.store.status = {alive: '0', gbo: 'active', gbo_src: 'ged'};
  assert.equal(t.boostStatus(), '守护未运行');
  t.store.status.alive = '1';
  t.store.conf.STRATEGY = 'smart';
  assert.equal(t.boostStatus(), '仅固定封顶模式生效');
});

test('Native bridge returns each callback and removes it on timeout', async () => {
  const callbacks = [];
  const { t, s, timers } = context({ SOC_APP_NATIVE: { execAsync: (cmd, id) => callbacks.push(id) } });
  const a = t.rawExec('one'), b = t.rawExec('two');
  s[`__sfcb_${callbacks[1]}`](JSON.stringify({ code: 0, stdout: 'two' }));
  s[`__sfcb_${callbacks[0]}`](JSON.stringify({ code: 7, stderr: 'E/BUSY' }));
  assert.equal((await a).errno, 7);
  assert.equal((await b).stdout, 'two');
  const pending = t.rawExec('slow');
  for (const { f, ms } of [...timers.values()]) if (ms === 12000) f();
  assert.equal((await pending).errno, -1);
  assert.equal(s[`__sfcb_${callbacks[2]}`], undefined);
});

test('Manager resolves only active modules, not pending update paths', async () => {
  const { t } = context({ kernelsu: { exec: cmd => {
    assert(!cmd.includes('/modules_update/'));
    return { code: 0, stdout: cmd.includes('/ap/modules/') ? 'ver=2.5\n' : '' };
  } } });
  assert.equal(await t.findRoot(), '/data/adb/ap/modules/soc_freqcap');
});

test('Native dispatch uses the validated legacy API under a renamed active root', async () => {
  const root = '/data/adb/ksu/modules/renamed';
  const native = {moduleRoot: () => root, moduleApi: () => root + '/webroot/api.sh'};
  const {t, s} = context({SOC_APP_NATIVE: native});
  native.execAsync = (cmd, id) => {
    assert(cmd.includes(`sh '${root}/webroot/api.sh' 'status'`));
    s[`__sfcb_${id}`](JSON.stringify({code: 0, stdout: 'ver=2.5\n__SOCFREQ_RC__=0\n'}));
  };
  assert.equal((await t.api('status')).trim(), 'ver=2.5');
});

test('Failed preset query does not claim the SoC has no preset', async () => {
  const {t} = context();
  t.setApi(() => Promise.reject(new Error('timeout')));
  assert.equal((await t.refreshPreset()).unavailable, '1');
  t.setApi(() => Promise.resolve('none=1\nsoc=UNKNOWN'));
  assert.equal((await t.refreshPreset()).none, '1');
});

test('Native and manager use the same installed package universe', async () => {
  const { t } = context({ SOC_APP_NATIVE: { apps: () => 'com.example.local\tLocal' } });
  t.setApi(cmd => {
    assert.equal(cmd, 'apps_list');
    return Promise.resolve('com.example.local\ncom.example.otheruser\n');
  });
  await t.loadAllApps();
  assert.deepEqual(Array.from(t.appData.all, x => x.pkg), ['com.example.local','com.example.otheruser']);
});

test('Back closes a real sheet first, then returns from monitor to tune', () => {
  const { t, s, get } = context();
  t.go('monitor');
  t.openSheet('sample', 'text', []);
  assert.equal(s.sfBack(), true);
  assert.equal(t.route.tab, 'monitor');
  assert.equal(s.sfBack(), true);
  assert(get('p-tune').classList.contains('on'));
});

test('Startup error in App remains an error; demo binds appearance and actions', async () => {
  const { t, s, get } = context({ SOC_APP_NATIVE: { execAsync() {}, isDemo: () => false } });
  t.setRender(() => {});
  t.setApi(() => Promise.reject(new Error('E/DUMP')));
  t.boot();
  await tick();
  assert.equal(t.store.ready, false);
  assert.match(get('pageSub').textContent, /连接/);
  const demo = context({ SOC_APP_NATIVE: { execAsync() {}, isDemo: () => true } });
  demo.t.setRender(() => {});
  demo.t.boot();
  assert.equal(demo.t.store.ready, true);
  assert(demo.get('pauseBtn').listeners.click?.length);
  assert.equal(demo.s.document.documentElement.getAttribute('data-theme'), 'light');
});

test('One scene action calls one preset API, and a failure never sends a second write', async () => {
  const { t } = context();
  const calls = [];
  t.store.preset = { none: '0' };
  t.setRender(() => {});
  t.setApi((cmd, ...args) => {
    calls.push([cmd, ...args]);
    return cmd === 'preset_apply' ? Promise.reject(new Error('E/RANGE')) : Promise.resolve('GPU_PCT=50');
  });
  await t.applyScene('sav');
  await tick();
  assert.equal(calls.filter(([cmd]) => /^preset_apply|conf_set/.test(cmd)).length, 1);
  assert.deepEqual(calls[0], ['preset_apply', 'sav']);
});

test('Timeout reconciles without resending the lost batch or freezing newer changes', async () => {
  const { t } = context();
  const calls = [];
  t.setRender(() => {});
  t.setApi((cmd, ...args) => {
    if (cmd === 'conf_get' || cmd === 'conf_sync') return Promise.resolve('GPU_PCT=50\n');
    assert.equal(cmd, 'conf_set_many');
    calls.push(args);
    if (calls.length === 1) return Promise.reject(new Error('调用超时'));
    return Promise.resolve('OK 1');
  });
  await t.refreshConf();
  t.store.ready = true;
  t.commit({ GPU_PCT: 60 }, { now: true });
  await tick();
  assert(t.uncertain);
  t.commit({ GPU_PCT: 70 }, { now: true });
  await t.reconcileUncertain();
  await tick();
  assert.deepEqual(calls, [['GPU_PCT=60'],['GPU_PCT=70']]);
  assert.equal(t.uncertain, null);
  assert.equal(t.store.conf.GPU_PCT, '70');
});

test('String-only and native bridges use the real shell exit code', async () => {
  const { t } = context({ magisk: { exec: cmd => cmd.includes('__SOCFREQ_RC__')
    ? 'E/STOP\n\n__SOCFREQ_RC__=7\n' : 'ver=2.5\n' } });
  await assert.rejects(t.api('pause'), /E\/STOP/);
});

test('A non-game application scene uses the same persistent command in both runtimes', async () => {
  for (const environment of [{}, { SOC_APP_NATIVE: {} }]) {
    const { t } = context(environment);
    const calls = [];
    t.setApi((...args) => { calls.push(args); return Promise.resolve('OK 1'); });
    await t.applyMode({ pkg: 'com.example.app' }, 'video');
    assert.deepEqual(calls, [['app_scene_set', 'video', 'com.example.app']]);
  }
});

test('Fresh controller reads persisted scene and ignores old local labels', async () => {
  const { t, s } = context();
  s.localStorage.setItem('socfreq-mode-com.example.app', 'reading');
  t.setApi(() => Promise.resolve('video=com.example.app\r\nvideo_cpu_big=48\n'));
  await t.loadCat();
  assert.equal(t.appScene('com.example.app', null), 'video');
  assert.equal(t.appScene('com.example.app', {from:'mode',mode:'73'}), 'custom');
  assert.equal(t.appScene('com.example.app', {from:'game'}), 'game');
});

test('Main app list renders category tag and deep sleep exposes its picker', async () => {
  const { t, get } = context();
  t.appData.all = [{pkg:'com.example.app',label:'测试应用'}];
  t.setApi(() => Promise.resolve('video=com.example.app\n'));
  await t.loadCat();
  t.renderApps();
  const row = get('appList').children.find(n => n.className === 'approw');
  assert(row?.children.some(n => n.textContent === '视频'));
  t.appData.doze = {enable:'1',alive:'1',whitelist:[]};
  t.setAppTab('doze');
  t.renderApps();
  assert.equal(get('appAddBtn').hidden, false);
});

test('Changing only GPU shows custom; smart mode does not allow cap slider edits', () => {
  const { t, get } = context();
  t.store.preset = {bal_big:'65',bal_gpu:'100'};
  t.store.conf = {STRATEGY:'cap',CPU_PCT_BIG:'65',GPU_PCT:'100'};
  assert.equal(t.sceneOf(), 'bal');
  t.store.conf.GPU_PCT = '99';
  assert.equal(t.sceneOf(), 'custom');
  t.store.conf.STRATEGY = 'smart';
  t.renderStrength();
  assert.equal(get('strSlider').disabled, true);
});

test('Pause marker alone does not claim that the core already stopped', () => {
  const { t } = context();
  assert.equal(t.stateInfo({paused:'1',alive:'1'}).t, '正在停止');
  assert.equal(t.stateInfo({paused:'1',alive:'0'}).t, '已暂停');
  assert.equal(t.stateInfo({disabled:'1',paused:'0',alive:'1'}).t, '模块已停用');
});

test('Non-preset strength persists with caps and survives refresh and a fresh page', async () => {
  const { t, s, get } = context();
  const conf = { STRATEGY: 'cap', CPU_PCT_BIG: '45', GPU_PCT: '36' };
  const calls = [];
  const api = (cmd, ...args) => {
    if (cmd === 'conf_set_many') {
      calls.push(args);
      for (const item of args) { const [k, v] = item.split('='); conf[k] = v; }
    }
    return Promise.resolve(Object.entries(conf).map(x => x.join('=')).join('\n'));
  };
  t.store.ready = true;
  t.setApi(api);
  await t.refreshConf();
  t.bindEvents();
  const slider = get('strSlider');
  slider.value = 76;
  slider.listeners.input[0](); slider.listeners.change[0]();
  assert.equal(s.__sfAction('refresh'), true);
  await tick();
  assert.equal(calls.length, 0);
  assert.equal(slider.value, 76);
  assert.equal(get('draftBar').hidden, false);
  get('draftSave').listeners.click[0]();
  await tick();
  assert.equal(calls.length, 1);
  assert(calls[0].includes('PERF_STRENGTH=76'));
  assert(calls[0].some(x => x.startsWith('GPU_PCT=')));
  assert.equal(get('strSlider').value, 76);
  assert.equal(get('draftBar').hidden, true);
  const next = context();
  next.t.setApi(api);
  await next.t.refreshConf();
  next.t.renderStrength();
  assert.equal(next.get('strSlider').value, 76);
});

test('Slide drafts are discardable and remain editable after a rejected or unconfirmed save', async () => {
  const {t, get} = context();
  t.store.ready = true;
  let writes = 0, failure = 'E/RANGE';
  t.setApi((cmd, ...args) => {
    if (cmd === 'conf_set_many') {
      writes++;
      assert(args.includes('BATT_LOW=21'));
      return Promise.reject(new Error(failure));
    }
    return Promise.resolve('STRATEGY=cap\nBATT_LOW=20\nGPU_PCT=36');
  });
  await t.refreshConf();
  t.stageCap('GPU_PCT', 50, 36);
  t.stageCap('GPU_PCT', 36, 36);
  assert.equal(get('draftBar').hidden, true);
  t.stageSliders({BATT_LOW: 21});
  await t.saveSliders();
  assert.equal(writes, 1);
  assert.equal(get('draftBar').hidden, false);
  assert.equal(get('draftSave').disabled, false);
  failure = 'timeout';
  await t.saveSliders();
  assert.equal(get('draftSave').disabled, true);
  await t.reconcileUncertain();
  assert.equal(writes, 2);
  assert.equal(get('draftBar').hidden, false);
  t.discardSliders();
  assert.equal(get('draftBar').hidden, true);
  assert.equal(t.store.conf.BATT_LOW, '20');
});

test('Category save is a visible sheet action, written as one mutation and verified', async () => {
  const { t, s } = context();
  const calls = [];
  t.appData.cat = { video_cpu_little: '80', video_cpu_big: '45', video_gpu: '22' };
  t.setApi((cmd, ...args) => {
    calls.push([cmd, ...args]);
    return Promise.resolve(cmd === 'cat_get' ? 'video_cpu_little=72\nvideo_cpu_big=50\nvideo_gpu=0\n' : 'OK');
  });
  t.openCatEdit('video', '视频');
  const sheet = s.document.body.children.find(n => n.id === 'sfSheet');
  const [little, big, gpu] = sheet.querySelectorAll('input[type=range]');
  little.value = '72'; big.value = '50'; gpu.value = '0';
  const save = sheet.children[0].children.at(-1).children.find(x => x.textContent === '保存');
  assert(save);
  save.onclick();
  await tick();
  assert.deepEqual(calls, [['cat_set_many', 'video', '72', '50', '0'], ['cat_get']]);
  assert.equal(t.appData.cat.video_gpu, '0');
  assert(!s.document.body.children.includes(sheet));
});

test('A successful smart toggle still unlocks writes if page rendering fails', async () => {
  const { t } = context();
  const calls = [];
  t.store.ready = true;
  t.setRender(() => { throw new Error('test render failure'); });
  t.setApi((cmd, ...args) => { calls.push([cmd,...args]); return Promise.resolve('OK'); });
  t.commit({STRATEGY: 'smart'}, {now: true});
  await tick();
  assert.equal(t.store.conf.STRATEGY, 'smart');
  assert.equal(t.uncertain, null);
  t.commit({STRATEGY: 'cap'}, {now: true});
  await tick();
  assert.deepEqual(calls.filter(x => x[0] === 'conf_set_many'), [
    ['conf_set_many','STRATEGY=smart'], ['conf_set_many','STRATEGY=cap']
  ]);
});

test('Import sheet keeps pixel bounds and a close control as keyboard resizes', () => {
  const listeners = new Map();
  const viewport = { height: 620, offsetTop: 0,
    addEventListener(k,f) { listeners.set(k, f); },
    removeEventListener(k,f) { if (listeners.get(k) === f) listeners.delete(k); }
  };
  const { t, s } = context({ visualViewport: viewport });
  const sheet = t.importConf();
  assert.equal(sheet.root.style.height, '620px');
  assert.equal(sheet.root.children[0].style.maxHeight, '558px');
  assert(!sheet.root.children[0].style.cssText.includes('dvh'));
  viewport.height = 216; viewport.offsetTop = 36;
  listeners.get('resize')();
  assert.equal(sheet.root.style.top, '36px');
  assert.equal(sheet.root.style.height, '216px');
  assert.equal(sheet.root.children[0].style.maxHeight, '216px');
  assert.equal(sheet.body.children[0].tagName, 'TEXTAREA');
  sheet.root.children[0].children[1].children.find(x => x.textContent === '关闭').onclick();
  assert(!s.document.body.children.includes(sheet.root));
  assert.equal(listeners.size, 0);
});

test('Export can be dismissed while reading; late response never reopens it', async () => {
  const { t, s } = context({ innerHeight: 0, screen: { height: 480 }, devicePixelRatio: 3 });
  let reply;
  t.setApi(cmd => {
    assert.equal(cmd, 'conf_export');
    return new Promise(resolve => { reply = resolve; });
  });
  const reading = t.exportConf();
  const sheet = s.document.body.children.find(n => n.id === 'sfSheet');
  assert.equal(sheet.style.height, '480px');
  assert.equal(sheet.children[0].children.at(-1).firstChild.disabled, true);
  t.go('me');
  reply('GPU_PCT=36');
  await reading;
  assert(!s.document.body.children.some(n => n.id === 'sfSheet'));
  t.setApi(() => Promise.resolve('GPU_PCT=36'));
  await t.exportConf();
  const result = s.document.body.children.find(n => n.id === 'sfSheet');
  assert.equal(result.children[0].children[2].firstChild.textContent, 'GPU_PCT=36');
  assert.equal(result.children[0].children.at(-1).firstChild.disabled, false);
  assert.equal(s.sfBack(), true);
  assert(!s.document.body.children.includes(result));
});

test('Smart strategy reads saved category caps without visiting the apps tab', async () => {
  const { t, s } = context();
  const calls = [];
  let reply;
  t.setApi(cmd => { calls.push(cmd); return new Promise(resolve => { reply = resolve; }); });
  t.openAdv('fsm');
  assert.deepEqual(calls, ['cat_get']);
  assert.equal(t.catLine('video'), '正在读取…');
  t.openCatEdit('video', '视频');
  assert(!s.document.body.children.some(n => n.id === 'sfSheet'));
  reply('video_cpu_little=45\nvideo_cpu_big=40\nvideo_gpu=32\n' +
        'social_cpu=51\nsocial_gpu=0\nreading_cpu_little=39\nreading_cpu_big=33\nreading_gpu=28');
  await tick();
  assert.equal(t.catLine('video'), '小核 45% · 大核 40% · GPU 32%');
  assert.equal(t.catLine('social'), '小核 51% · 大核 51% · GPU 不限');
  assert.equal(t.catLine('reading'), '小核 39% · 大核 33% · GPU 28%');
  t.openCatEdit('video', '视频');
  const sheet = s.document.body.children.find(n => n.id === 'sfSheet');
  assert.deepEqual(sheet.querySelectorAll('input[type=range]').map(n=>n.value), [45,40,32]);
});

test('Failed or incomplete category read cannot open a zero-valued editor', async () => {
  const { t, s } = context();
  const calls = [];
  t.setApi(cmd => { calls.push(cmd); return Promise.reject(new Error('E/WRITE')); });
  t.openAdv('fsm');
  await tick();
  assert.match(t.catLine('video'), /未读到/);
  t.setApi(cmd => { calls.push(cmd); return Promise.resolve('video_cpu_little=45'); });
  t.openCatEdit('video', '视频');
  await tick();
  assert.deepEqual(calls, ['cat_get','cat_get']);
  assert.match(t.catLine('video'), /未读到/);
  assert(!s.document.body.children.some(n => n.id === 'sfSheet'));
});

(async () => {
  let failures = 0;
  for (const [name, fn] of tests) {
    try { await fn(); console.log('ok  ', name); }
    catch (e) { failures++; console.error('FAIL', name, e.message); }
  }
  console.log(`${tests.length-failures}/${tests.length} passed`);
  process.exitCode = failures ? 1 : 0;
})();
