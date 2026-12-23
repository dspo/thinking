(function () {
    const ctx = globalThis.__ctx;
    const NativeDate = Date;
    globalThis.Date = new Proxy(NativeDate, {
        get(target, prop, receiver) {
            if (prop === 'now') return () => ctx.now();
            return Reflect.get(target, prop, receiver);
        },
        construct(target, args, newTarget) {
            if (args.length === 0) return new target(ctx.now());
            return Reflect.construct(target, args, newTarget);
        }
    });
    Math.random = () => ctx.random();
    globalThis.fetch = undefined;
    globalThis.process = undefined;
    globalThis.require = undefined;
    globalThis.fs = undefined;
    globalThis.Buffer = undefined;
    globalThis.setTimeout = (fn, ms, ...args) => ctx.__setTimeout(fn, ms, args);
    globalThis.clearTimeout = () => undefined;
})();
