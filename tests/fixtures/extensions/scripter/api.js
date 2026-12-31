// Runs in the extension's own world, once a document, before its first user
// script, and gives each user script what it may use.
const runs = (globalThis.runs || 0) + 1;
globalThis.runs = runs;

browser.userScripts.onBeforeScript.addListener(script => {
    const found = [];
    const { global } = script;
    script.defineGlobals({
        metadataName: script.metadata && script.metadata.name + script.metadata.list.length,
        echo: value => value,
        given(object, list) {
            found.push(object.word, typeof object.method, typeof object.computed, list.includes(2), list.length);
            const raw = object.wrappedJSObject;
            found.push(raw.method("called"), raw.computed, raw.method instanceof global.Function.wrappedJSObject);
            return true;
        },
        proxied(value) {
            found.push(Array.isArray(value), value.length, value[0], Object.getPrototypeOf(value) === global.Object.prototype);
        },
        fails(how) {
            throw how === "own" ? new Error("a secret of the extension") : how === "theirs" ? new global.TypeError("for the user script") : how;
        },
        leaks: () => ({ secret: true }),
        later: async how => {
            if (how === "leak")
                return {};
            if (how === "fail")
                throw new Error("a secret of the extension");
            return how;
        },
        nested: { deep: { list: [1, , "three"] }, call: () => window, date: new Date(0) },
        assigns() {
            const made = script.export({});
            made.leak = {};
        },
        hasSame: (win, doc) => win === window && doc === document,
        report(words) { browser.test.sendMessage("script", `runs=${runs} ${words} given=${found.join(",")}`); },
        reportWorld(...words) { browser.test.sendMessage("world", words.join(",")); },
    });
    Object.defineProperty(global, "viaGlobal", { set: script.export(value => { found.push("set:" + value); }), configurable: true });
    global.evaluated = global.eval("typeof browser + typeof chrome + typeof cloneInto");
    // The page's own object goes to the user script as the page has it.
    global.pageSettings = window.wrappedJSObject.settings;
    global.copy = cloneInto({ a: [1], f: () => "from the extension" }, global, { cloneFunctions: true });
});
