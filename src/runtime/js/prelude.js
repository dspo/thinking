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
    globalThis.clearTimeout = (id) => ctx.__clearTimeout(id);
    function makeSignal() {
        let aborted = false;
        const listeners = [];
        return {
            get aborted() { return aborted; },
            throwIfAborted() {
                if (aborted) {
                    const err = new Error('aborted');
                    err.name = 'AbortError';
                    err.code = 'aborted';
                    throw err;
                }
            },
            addEventListener(type, fn) {
                if (type !== 'abort' || aborted) return;
                listeners.push(fn);
            },
            _abort() {
                if (aborted) return;
                aborted = true;
                const copy = [...listeners];
                listeners.length = 0;
                for (const fn of copy) fn();
            }
        };
    }
    globalThis.__makeSignal = makeSignal;
    ctx.signal = makeSignal();
    globalThis.__thinkingAbortStep = () => ctx.signal._abort();
})();
