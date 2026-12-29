// The extension API as an extension's own pages see it: `chrome` and
// `browser`, two names for the same objects. Run once in the realm of a
// page served from an extension's origin, before any script of the page,
// with the realm's global and the bridge to the host (bindings/
// Extension.cpp): what the extension is, its words, and `call`, which
// answers a method's name and its arguments as JSON with a result as JSON
// or an error's words (ext/Api.h gives each name its meaning).
//
// Every method that answers later returns a promise, and takes a callback
// as its last argument in place of one, as both browsers' do; a failure is
// the promise's rejection, or `runtime.lastError` while the callback runs.
(function (global, bridge) {
"use strict";

const JSONParse = JSON.parse;
const JSONStringify = JSON.stringify;
const Promise_ = Promise;
const Error_ = Error;
const TypeError_ = TypeError;
const ObjectKeys = Object.keys;
const ObjectFreeze = Object.freeze;
const ObjectDefineProperty = Object.defineProperty;
const ArrayIsArray = Array.isArray;
const hasOwn = Object.prototype.hasOwnProperty;
const queueMicrotask_ = global.queueMicrotask;
const console_ = global.console;

const id = bridge.id;
const base = bridge.base;

// --- Events ------------------------------------------------------------------------
// An event of the API: listeners added and removed, and `fire` kept apart
// for the code here that raises it.
function makeEvent()
{
    const listeners = [];
    const event = {
        addListener(listener) {
            if (typeof listener === "function" && listeners.indexOf(listener) < 0)
                listeners.push(listener);
        },
        removeListener(listener) {
            const at = listeners.indexOf(listener);
            if (at >= 0)
                listeners.splice(at, 1);
        },
        hasListener(listener) { return listeners.indexOf(listener) >= 0; },
        hasListeners() { return listeners.length > 0; },
    };
    const fire = function (...args) {
        for (const listener of listeners.slice()) {
            try {
                listener(...args);
            } catch (error) {
                console_.error(error);
            }
        }
    };
    return { event, fire };
}

// --- Calls -------------------------------------------------------------------------
let lastError;
let lastErrorRead = false;

// One call to the host: its result parsed, or an Error of its words.
function ask(method, args)
{
    return new Promise_(function (resolve, reject) {
        let answer;
        try {
            answer = JSONParse(bridge.call(method, JSONStringify(args === undefined ? {} : args)));
        } catch (error) {
            reject(error);
            return;
        }
        if (typeof answer.error === "string")
            reject(new Error_(answer.error));
        else
            resolve(answer.result);
    });
}

// A method of the API from the function that makes its promise: called
// with a function as its last argument, that is its callback.
function method(make)
{
    return function (...args) {
        const callback = args.length > 0 && typeof args[args.length - 1] === "function" ? args.pop() : undefined;
        let promise;
        try {
            promise = Promise_.resolve(make(...args));
        } catch (error) {
            if (callback === undefined)
                throw error;
            promise = Promise_.reject(error);
        }
        if (callback === undefined)
            return promise;
        promise.then(function (value) {
            callback(value);
        }, function (error) {
            lastError = { message: error && error.message !== undefined ? String(error.message) : String(error) };
            lastErrorRead = false;
            try {
                callback();
            } finally {
                if (!lastErrorRead)
                    console_.error("Unchecked runtime.lastError: " + lastError.message);
                lastError = undefined;
            }
        });
        return undefined;
    };
}

function unsupported(name)
{
    return method(function () {
        throw new Error_(name + " is not supported yet.");
    });
}

// --- The manifest and the words ----------------------------------------------------
function message(name, substitutions)
{
    if (typeof name !== "string")
        throw new TypeError_("i18n.getMessage: the message's name must be a string");
    let list = [];
    if (ArrayIsArray(substitutions))
        list = substitutions.map(String);
    else if (substitutions !== undefined && substitutions !== null)
        list = [String(substitutions)];
    if (list.length > 9)
        return undefined;
    const text = bridge.message(name, ...list);
    return text === undefined ? "" : text;
}

function localized(value)
{
    if (typeof value === "string") {
        return value.replace(/__MSG_([A-Za-z0-9_@]+?)__/g, function (whole, name) {
            const text = bridge.message(name);
            return text === undefined ? "" : text;
        });
    }
    if (ArrayIsArray(value))
        return value.map(localized);
    if (value !== null && typeof value === "object") {
        const out = {};
        for (const key of ObjectKeys(value))
            out[key] = localized(value[key]);
        return out;
    }
    return value;
}

let manifestText;
function manifest()
{
    if (manifestText === undefined)
        manifestText = JSONStringify(localized(JSONParse(bridge.manifest)));
    // A copy for every asker: one page's changes are not another's.
    return JSONParse(manifestText);
}

function urlOf(path)
{
    if (typeof path !== "string")
        throw new TypeError_("runtime.getURL: the path must be a string");
    return base + (path.charAt(0) === "/" ? path.slice(1) : path);
}

// --- runtime -----------------------------------------------------------------------
const onMessage = makeEvent();
const onConnect = makeEvent();
const runtime = {
    id,
    getURL: urlOf,
    getManifest: manifest,
    getPlatformInfo: method(function () { return ask("runtime.getPlatformInfo"); }),
    getBrowserInfo: method(function () {
        return { name: "Sashfold", vendor: "Sashfold", version: bridge.version, buildID: bridge.version };
    }),
    openOptionsPage: method(function () {
        const page = manifest();
        const path = page.options_ui && page.options_ui.page || page.options_page;
        if (typeof path !== "string")
            throw new Error_("The extension has no options page.");
        global.open(urlOf(path));
    }),
    setUninstallURL: method(function () {}),
    reload() { global.location.reload(); },
    // No other part of the extension is running to hear it yet.
    sendMessage: method(function () {
        throw new Error_("Could not establish connection. Receiving end does not exist.");
    }),
    connect() { throw new Error_("runtime.connect is not supported yet."); },
    connectNative() { throw new Error_("runtime.connectNative is not supported yet."); },
    sendNativeMessage: unsupported("runtime.sendNativeMessage"),
    onMessage: onMessage.event,
    onMessageExternal: makeEvent().event,
    onConnect: onConnect.event,
    onConnectExternal: makeEvent().event,
    onInstalled: makeEvent().event,
    onStartup: makeEvent().event,
    onSuspend: makeEvent().event,
    onSuspendCanceled: makeEvent().event,
    onUpdateAvailable: makeEvent().event,
};
ObjectDefineProperty(runtime, "lastError", {
    get() {
        lastErrorRead = true;
        return lastError;
    },
    enumerable: true,
    configurable: true,
});

// --- i18n --------------------------------------------------------------------------
const i18n = {
    getMessage: message,
    getUILanguage() { return bridge.locale; },
    getAcceptLanguages: method(function () {
        const languages = global.navigator && global.navigator.languages;
        return languages ? Array.from(languages) : [bridge.locale];
    }),
    detectLanguage: method(function () { return { isReliable: false, languages: [] }; }),
};

// --- storage -----------------------------------------------------------------------
const storageChanged = makeEvent();

// What the host answers a change with — each key and the JSON its value had,
// or null — as the changes the event names, given the values now stored.
function tellOfChanges(area, areaEvent, replaced, stored)
{
    const changes = {};
    let any = false;
    for (const key of ObjectKeys(replaced)) {
        const change = {};
        const before = replaced[key];
        const after = stored !== undefined && hasOwn.call(stored, key) ? stored[key] : undefined;
        if (before === after)
            continue;
        if (before !== null)
            change.oldValue = JSONParse(before);
        if (after !== undefined)
            change.newValue = JSONParse(after);
        changes[key] = change;
        any = true;
    }
    if (!any)
        return;
    queueMicrotask_(function () {
        areaEvent.fire(changes, area);
        storageChanged.fire(changes, area);
    });
}

function makeArea(area)
{
    const changed = makeEvent();
    const namesOf = function (keys, what) {
        if (typeof keys === "string")
            return [keys];
        if (ArrayIsArray(keys))
            return keys.map(String);
        throw new TypeError_("storage." + area + "." + what + ": the keys must be a string or a list of strings");
    };
    return {
        get: method(function (keys) {
            let names = null;
            let defaults;
            if (typeof keys === "string") {
                names = [keys];
            } else if (ArrayIsArray(keys)) {
                names = keys.map(String);
            } else if (keys !== null && keys !== undefined) {
                if (typeof keys !== "object")
                    throw new TypeError_("storage." + area + ".get: the keys must be a string, a list or an object");
                defaults = keys;
                names = ObjectKeys(keys);
            }
            return ask("storage.get", { area, keys: names }).then(function (found) {
                const out = {};
                if (defaults !== undefined) {
                    // Through JSON, as a stored value would have gone.
                    for (const key of ObjectKeys(defaults)) {
                        const text = JSONStringify(defaults[key]);
                        if (text !== undefined)
                            out[key] = JSONParse(text);
                    }
                }
                for (const key of ObjectKeys(found))
                    out[key] = JSONParse(found[key]);
                return out;
            });
        }),
        set: method(function (items) {
            if (items === null || typeof items !== "object" || ArrayIsArray(items))
                throw new TypeError_("storage." + area + ".set: the items must be an object");
            const list = [];
            const stored = {};
            for (const key of ObjectKeys(items)) {
                const text = JSONStringify(items[key]);
                if (text === undefined)
                    continue; // a function, or undefined: nothing to store
                list.push([key, text]);
                stored[key] = text;
            }
            return ask("storage.set", { area, items: list }).then(function (replaced) {
                tellOfChanges(area, changed, replaced, stored);
            });
        }),
        remove: method(function (keys) {
            return ask("storage.remove", { area, keys: namesOf(keys, "remove") }).then(function (replaced) {
                tellOfChanges(area, changed, replaced);
            });
        }),
        clear: method(function () {
            return ask("storage.clear", { area }).then(function (replaced) {
                tellOfChanges(area, changed, replaced);
            });
        }),
        getBytesInUse: method(function (keys) {
            const names = keys === null || keys === undefined ? null : namesOf(keys, "getBytesInUse");
            return ask("storage.bytes", { area, keys: names });
        }),
        setAccessLevel: method(function () {}),
        onChanged: changed.event,
    };
}

const local = makeArea("local");
local.QUOTA_BYTES = 10485760;
const sync = makeArea("sync");
sync.QUOTA_BYTES = 102400;
sync.QUOTA_BYTES_PER_ITEM = 8192;
sync.MAX_ITEMS = 512;
sync.MAX_WRITE_OPERATIONS_PER_HOUR = 1800;
sync.MAX_WRITE_OPERATIONS_PER_MINUTE = 120;
const session = makeArea("session");
session.QUOTA_BYTES = 10485760;
// What an administrator sets for the extension: nothing, here.
const managed = {
    get: method(function () { return {}; }),
    getBytesInUse: method(function () { return 0; }),
    set: method(function () { throw new Error_("storage.managed is read-only."); }),
    remove: method(function () { throw new Error_("storage.managed is read-only."); }),
    clear: method(function () { throw new Error_("storage.managed is read-only."); }),
    onChanged: makeEvent().event,
};
const storage = { local, sync, session, managed, onChanged: storageChanged.event };

// --- permissions, extension --------------------------------------------------------
function declared()
{
    const from = manifest();
    const names = [];
    const origins = [];
    const sort = function (list) {
        for (const entry of ArrayIsArray(list) ? list : []) {
            if (typeof entry !== "string")
                continue;
            (entry === "<all_urls>" || entry.indexOf("://") >= 0 ? origins : names).push(entry);
        }
    };
    sort(from.permissions);
    sort(from.host_permissions);
    return { permissions: names, origins };
}

const permissions = {
    getAll: method(declared),
    contains: method(function (wanted) {
        const have = declared();
        const all = function (list, among) {
            return (ArrayIsArray(list) ? list : []).every(function (entry) { return among.indexOf(entry) >= 0; });
        };
        return wanted !== null && typeof wanted === "object" && all(wanted.permissions, have.permissions) && all(wanted.origins, have.origins);
    }),
    // Asking the reader for more is not built yet: nothing more is granted.
    request: method(function () { return false; }),
    remove: method(function () { return false; }),
    onAdded: makeEvent().event,
    onRemoved: makeEvent().event,
};

const extension = {
    getURL: urlOf,
    inIncognitoContext: bridge.privateTab,
    getBackgroundPage() { return null; },
    getViews() { return [global]; },
    isAllowedIncognitoAccess: method(function () { return bridge.privateAllowed; }),
    isAllowedFileSchemeAccess: method(function () { return false; }),
};

const api = { runtime, i18n, storage, permissions, extension };
ObjectDefineProperty(global, "chrome", { value: api, writable: true, enumerable: false, configurable: true });
ObjectDefineProperty(global, "browser", { value: api, writable: true, enumerable: false, configurable: true });
})
