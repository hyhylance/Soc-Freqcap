/* SPDX-License-Identifier: GPL-3.0-only */
(function (global) {
  'use strict';
  const errors = {
    UNAUTHORIZED: '请先在「我的」登录。', SESSION_EXPIRED: '登录已过期，请重新登录。',
    INVALID_CREDENTIALS: '账号或密码不正确。', INVALID_CREDENTIAL_FORMAT: '请检查账号和密码格式。',
    USERNAME_TAKEN: '账号不可用，请换一个账号名。', ACCOUNT_EXISTS: '账号不可用，请换一个账号名。',
    RATE_LIMITED: '尝试次数过多，请稍后再试。', AUTH_BUSY: '登录服务正忙，请稍后再试。',
    CLIENT_BUSY: '还有操作在处理，请稍等。', SERVER_BUSY: '服务繁忙，请稍候重试。',
    NETWORK_ERROR: '网络暂不可用。可重试同一请求，不会重复扣次数。',
    SERVICE_UNAVAILABLE: '无法连接云端服务，请稍后重试。', AI_NOT_CONFIGURED: '云端暂未启用 AI。',
    BACKEND_NOT_CONFIGURED: '当前构建没有配置 SOC 云端地址。',
    AI_UNAVAILABLE: '云端 AI 暂不可用，本次不扣次数。', AI_BUSY: 'AI 正在处理其他请求，请稍后。',
    AUTH_RATE_LIMITED: '登录操作过于频繁，请稍后重试。', AI_RATE_LIMITED: '请求太频繁，请稍后重试。',
    AI_INVALID_RESPONSE: 'AI 返回的建议未通过校验，本次不扣次数。',
    AI_UPSTREAM_FAILED: '上游 AI 请求未成功，本次不扣个人次数。',
    INVALID_TUNE_REQUEST: '设备或应用的数据不完整，没有发起 AI 调节。',
    INVALID_TUNING_GOAL: '提示词格式不支持或超长，本次没有请求 AI。',
    CONTEXT_TOO_LARGE: '设备数据与提示词合计过长，请缩短提示词后再试。',
    APP_TUNING_PROTECTED: '目标应用受本机豁免规则保护。',
    APP_SAMPLE_REQUIRED: '没有可用的目标应用前台采样。',
    TUNING_HARDWARE_REQUIRED: '当前硬件没有这类可调节的参数。',
    AI_PROVIDER_BILLING: '未确认 OpenCode Go 订阅额度，本次不扣个人次数。',
    RESERVATION_EXPIRED: '本次处理超时，可用同一请求重试。',
    QUOTA_EXHAUSTED: '今天已用完 3 次，北京时间 00:00 重置。',
    AI_DAILY_BUDGET: '全站今日 100 万 Token 已用完或已预留，北京时间 00:00 重置。',
    QUOTA_RESERVED: '剩余次数正在处理，请稍后。', AI_PENDING: '上一次申请还在处理中，稍后可继续重试。',
    REQUEST_IN_PROGRESS: '上一次申请还在处理中，稍后可继续重试。', REQUEST_ID_CONFLICT: '请求已改变，请重新生成。',
    SESSION_STORAGE: '无法安全保存登录状态，请重试。', BAD_RESPONSE: '服务返回的数据有误，请稍后再试。'
  };
  const retryable = /^(NETWORK_ERROR|SERVICE_UNAVAILABLE|CLIENT_BUSY|SERVER_BUSY|STORAGE_UNAVAILABLE|AI_(BUSY|PENDING|UPSTREAM_FAILED|RATE_LIMITED)|REQUEST_IN_PROGRESS|RESERVATION_EXPIRED|QUOTA_RESERVED)$/;
  function node(tag, cls, text) {
    const n = document.createElement(tag);
    if (cls) n.className = cls;
    if (text) n.textContent = text;
    return n;
  }
  function button(text, primary) {
    const n = node('button', primary ? 'btn primary' : 'btn', text);
    n.type = 'button';
    return n;
  }
  function field(text, control) {
    const label = node('label', 'sf-field');
    label.append(node('span', null, text), control);
    return label;
  }
  function statusLine() {
    const n = node('p', 'sf-note');
    n.setAttribute('role', 'status');
    n.setAttribute('aria-live', 'polite');
    return n;
  }
  function note(n, text, bad) { n.textContent = text || ''; n.dataset.error = bad ? 'true' : 'false'; }
  function tidyError(r) { return errors[r && r.error] || '操作没有完成，请稍后重试。'; }
  function onlyNumber(value, lo, hi) {
    if (typeof value !== 'number' && (typeof value !== 'string' || !/^-?\d+(?:\.\d+)?$/.test(value))) return null;
    const v = Number(value);
    return Number.isFinite(v) && v >= lo && v <= hi ? Math.round(v) : null;
  }
  function parseKv(text) {
    const out = Object.create(null);
    String(text || '').split('\n').forEach(l => {
      const p = l.indexOf('=');
      if (p > 0) out[l.slice(0, p)] = l.slice(p + 1).trim();
    });
    return out;
  }
  function requestId() {
    const arr = new Uint8Array(16);
    global.crypto.getRandomValues(arr);
    return Array.from(arr, v => v.toString(16).padStart(2, '0')).join('');
  }
  function bridgeCall(name, args, timeout) {
    return new Promise(resolve => {
      const id = 'cb_' + requestId(), callback = '__sfcb_' + id;
      function finish(r) { clearTimeout(timer); delete global[callback]; resolve(r); }
      const timer = setTimeout(() => finish({ok:false, error:'NETWORK_ERROR'}), timeout);
      global[callback] = data => {
        try { finish(JSON.parse(data)); } catch (_) { finish({ok:false, error:'BAD_RESPONSE'}); }
      };
      try { global.SOC_APP_NATIVE[name](...args, id); }
      catch (_) { finish({ok:false, error:'SERVICE_UNAVAILABLE'}); }
    });
  }
  function mount(adapter) {
    const native = global.SOC_APP_NATIVE || {};
    const available = typeof native.cloudAsync === 'function';
    const canProbe = typeof native.fpsAsync === 'function';
    const cloud = (op, body) => bridgeCall('cloudAsync', [op, JSON.stringify(body || {})], op === 'tune' ? 51000 : 20000);
    const account = {user:null, quota:null, busy:false, verified:false};
    const frame = {busy:false, result:null, message:'', bad:false};
    const me = document.getElementById('sfAccount');
    const refs = {};
    let aiPanel, framePanel;
    function syncAI() { if (aiPanel) aiPanel.sync(); }
    function aiBusy() { return Boolean(aiPanel && aiPanel.busy()); }

    function updateIdentity(r) {
      if (r.ok && r.user) {
        account.user = r.user; account.quota = r.quota; account.verified = true;
      } else if (r.error === 'UNAUTHORIZED' || r.error === 'SESSION_EXPIRED') {
        account.user = account.quota = null; account.verified = true;
      } else if (!r.ok) { account.verified = false; }
    }
    function quotaText() {
      if (!account.user || !account.quota) return '';
      const q = account.quota;
      return q.day + ' · 还可用 ' + q.remaining + ' / ' + q.limit + ' 次（北京时间 00:00 重置）';
    }
    function syncMe() {
      if (!refs.auth) return;
      refs.auth.hidden = Boolean(account.user) || !available;
      refs.logged.hidden = !account.user || !available;
      refs.label.textContent = account.user ? '已登录 · ' + account.user.username : '登录后可在「功能 → AI 调节」使用云端模型。';
      refs.quota.textContent = quotaText();
      refs.summary.hidden = !available;
      [refs.username, refs.password, refs.sign, refs.register, refs.logout, refs.refresh].forEach(n => n.disabled = account.busy || aiBusy());
    }
    async function identity(op, body, quiet) {
      if (!available || account.busy || aiBusy()) return;
      account.busy = true;
      syncMe(); syncAI();
      if (!quiet) note(refs.note, '正在连接…');
      try {
        const r = await cloud(op, body);
        if (op === 'logout' && r.ok) {
          account.user = account.quota = null; account.verified = true;
            note(refs.note, '已退出账号。');
        } else {
          if (r.ok || op === 'me' || r.error === 'UNAUTHORIZED') updateIdentity(r);
          note(refs.note, r.ok ? '' : (quiet && r.error === 'UNAUTHORIZED' ? '' : tidyError(r)), !r.ok);
        }
      } finally { account.busy = false; syncMe(); syncAI(); }
    }
    function mountMe() {
      if (!me) return;
      const label = node('h3', null, '账号');
      const summary = node('p');
      const detail = node('p', null, '当前环境没有原生账号接口，请用 Soc 智能限频 App。');
      detail.hidden = available;
      const auth = node('form', 'sf-form'); auth.hidden = true;
      const username = node('input'); username.autocomplete = 'username'; username.spellcheck = false;
      username.autocapitalize = 'none'; username.required = true; username.minLength = 3; username.maxLength = 32;
      username.pattern = '[A-Za-z0-9_][A-Za-z0-9_.\\-]{2,31}';
      const password = node('input'); password.type = 'password'; password.autocomplete = 'current-password';
      password.required = true; password.minLength = 8; password.maxLength = 128;
      const sign = button('登录', true), register = button('注册'); sign.type = 'submit';
      const actions = node('div', 'sf-actions'); actions.append(sign, register);
      auth.append(field('账号名（3–32 位字母、数字及 . _ -）', username), field('密码（至少 8 个字符）', password), actions);
      const logged = node('div', 'sf-actions'); logged.hidden = true;
      const logout = button('退出登录'), refresh = button('刷新额度'), q = node('p');
      logged.append(refresh, logout);
      auth.addEventListener('submit', e => { e.preventDefault(); send('login'); });
      register.addEventListener('click', () => send('register'));
      logout.addEventListener('click', () => identity('logout'));
      refresh.addEventListener('click', () => identity('me'));
      function send(op) {
        if (!auth.reportValidity()) return;
        const body = {username:username.value.trim(), password:password.value};
        password.value = '';
        identity(op, body);
      }
      Object.assign(refs, {label:summary, summary, quota:q, auth, logged, username, password, sign, register, logout, refresh, note:statusLine()});
      me.append(label, detail, summary, q, auth, logged, refs.note);
      syncMe();
    }
    function syncFrame() {
      if (!framePanel) return;
      const p = framePanel;
      const ready = canProbe && adapter.available();
      p.package.disabled = p.start.disabled = !ready || frame.busy;
      p.start.textContent = frame.busy ? '正在采样…' : '开始采样';
      p.result.textContent = frame.result ? frame.result.hz + ' 次/秒 · ' + (frame.result.backend === 'ebpf' ? 'eBPF' : 'tracefs') + ' · ' + frame.result.samples + ' 个间隔样本' : '未采样';
      note(p.status, ready ? frame.message : '需要最新版 App 和已安装模块。', ready && frame.bad);
    }
    function frameMount(parent) {
      if (!parent) return;
      if (!framePanel) {
        const card = node('div', 'card sf-feature');
        const target = node('input'); target.placeholder = '例如 com.example.game'; target.spellcheck = false;
        target.maxLength = 160; target.autocapitalize = 'none'; target.autocomplete = 'off'; target.setAttribute('list','sfFramePackageSuggestions');
        const apps = node('datalist'); apps.id = 'sfFramePackageSuggestions';
        const start = button('开始采样', true), status = statusLine(), result = node('p');
        const copy = node('p', null, '选择已运行应用。开始后有 5 秒切到目标，再采样约 3 秒；优先 eBPF，失败可降级 tracefs。帧提交速率不等于屏幕显示 FPS。');
        card.append(node('h3', null, '帧提交采样'), copy, field('应用包名', target), apps, start, status, result);
        target.addEventListener('focus', () => {
          apps.replaceChildren();
          for (const app of adapter.apps().slice(0, 200)) {
            if (!app || !/^[A-Za-z0-9_]+(?:\.[A-Za-z0-9_]+)+$/.test(app.pkg)) continue;
            const item = node('option'); item.value = app.pkg;
            item.label = String(app.label || ''); apps.append(item);
          }
        });
        start.addEventListener('click', startProbe);
        framePanel = {card, package:target, start, status, result};
      }
      if (framePanel.card.parentNode !== parent) parent.append(framePanel.card);
      syncFrame();
    }
    async function startProbe() {
      if (frame.busy || !canProbe || !adapter.available()) return;
      const target = framePanel.package.value.trim();
      if (!/^[A-Za-z0-9_]+(?:\.[A-Za-z0-9_]+)+$/.test(target) || target.length > 160) {
        frame.bad = true; frame.message = '请填写有效的 Android 应用包名。'; syncFrame(); return;
      }
      frame.busy = true; frame.result = null; frame.bad = false;
      frame.message = '请在 5 秒内切到目标应用，采样后回到这里查看。'; syncFrame();
      try {
        const r = await bridgeCall('fpsAsync', [target], 20000);
        const v = parseKv(r.stdout), hz = onlyNumber(v.fps, 0, 480), samples = onlyNumber(v.samples, 1, 100000);
        if (v.version === '1' && v.state === 'ok' && v.metric === 'buffer_submit' && ['ebpf','tracefs'].includes(v.backend) && hz !== null && samples !== null) {
          frame.result = {hz, pkg:target, backend:v.backend, samples, at:Date.now()};
          frame.message = '采样成功；结果默认只留在本机。';
        } else {
          frame.bad = true;
          frame.message = r.code === 78 ? '已装模块未包含 KTU 探针。' : r.code === 79 || v.state === 'exited' ? '目标进程未运行或在采样中退出。' :
            v.state === 'no_data' ? '没有足够帧事件；请保持目标应用在前台并播放动画。' : '本机未能连接 eBPF 或 tracefs 探针。';
        }
      } catch (_) { frame.bad = true; frame.message = '采样失败。'; }
      finally { frame.busy = false; syncFrame(); }
    }
    mountMe();
    if (available && global.SocAiPanel && global.SocContext && global.SocAiPrompts) {
      aiPanel=global.SocAiPanel.mount({ ...adapter, workload:pkg=>bridgeCall('workloadAsync',[pkg],22500) }, {
        user:()=>account.user && account.user.username, quota:quotaText, busy:()=>account.busy,
        exhausted:()=>Boolean(account.quota && account.quota.remaining===0 &&
          account.quota.day===new Date(Date.now()+8*3600000).toISOString().slice(0,10)),
        frame:()=>frame.result, requestId, error:tidyError, retryable:code=>retryable.test(code), update:syncMe,
        async tune(payload) {
          const r=await cloud('tune',payload);
          if (r.quota) account.quota=r.quota;
          if (!r.ok && (r.error==='UNAUTHORIZED'||r.error==='SESSION_EXPIRED')) updateIdentity(r);
          syncMe(); return r;
        }
      });
    }
    return {
      me: () => { if (me) identity('me', undefined, true); },
      ai: (parent,target) => {
        if (aiPanel) { aiPanel.show(parent,target); if (me) identity('me',undefined,true); }
        else parent.append(node('p','seghint','请在最新版 App 中使用 AI 调节。'));
      }, frame: frameMount,
      refreshAiMode: force => { if (aiPanel) aiPanel.refreshMode(force); },
      leaveAi: () => { if (aiPanel) aiPanel.leave(); },
      reconcile: () => { syncAI(); syncFrame(); }
    };
  }
  global.SocFeatures = {mount};
})(window);
