(function () {
  const s = globalThis.__sandbox;
  const NativeDate = Date;
  globalThis.Date = new Proxy(NativeDate, {
    get(target, prop, receiver) {
      if (prop === 'now') return () => s.now();
      return Reflect.get(target, prop, receiver);
    },
    construct(target, args, newTarget) {
      if (args.length === 0) return new target(s.now());
      return Reflect.construct(target, args, newTarget);
    }
  });
  Math.random = () => s.random();

  const blocks = [];
  const infos = Array.isArray(s.toolInfos()) ? s.toolInfos() : [];
  const tools = Object.create(null);
  for (const info of infos) {
    if (!info || typeof info.name !== 'string') continue;
    tools[info.name] = (args) => s.callTool(info.name, args === undefined ? {} : args);
  }
  globalThis.tools = tools;
  globalThis.text = (value) => {
    const block = {
      type: 'text',
      text: String(value === undefined || value === null ? '' : value)
    };
    blocks.push(block);
    return block;
  };
  globalThis.image = (value) => {
    let block;
    if (value && typeof value === 'object' && !Array.isArray(value)) {
      block = Object.assign({}, value, { type: 'image' });
    } else {
      block = { type: 'image', data: value };
    }
    blocks.push(block);
    return block;
  };
  globalThis.store = (key, value) => s.store(String(key), value === undefined ? null : value);
  globalThis.load = (key) => s.load(String(key));
  globalThis.console = {
    log: (...args) => s.log(args.map((item) => {
      if (typeof item === 'string') return item;
      try { return JSON.stringify(item); } catch (err) { return String(item); }
    }).join(' '))
  };
  globalThis.describeTool = (name) => infos.find((info) => info && info.name === name) || null;
  globalThis.describeNamespace = () => infos.slice();
  globalThis.__sandboxFinish = (value) => {
    if (value !== undefined && value !== null) return value;
    if (blocks.length > 0) return blocks;
    return null;
  };
  globalThis.fetch = undefined;
  globalThis.process = undefined;
  globalThis.require = undefined;
  globalThis.Buffer = undefined;
  globalThis.setTimeout = undefined;
  globalThis.clearTimeout = undefined;
})();
