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
const ObjectAssign = Object.assign;
const ArrayIsArray = Array.isArray;
const Map_ = Map;
const indirectEval = global.eval;
const setTimeout_ = global.setTimeout;
const clearTimeout_ = global.clearTimeout;
const DateNow = Date.now;
const queueMicrotask_ = global.queueMicrotask;
const console_ = global.console;
const URL_ = global.URL;
const Event_ = global.Event;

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
    // Every listener called, in the order they were added; what each
    // returned, for the events whose listeners answer.
    const fire = function (...args) {
        const returned = [];
        for (const listener of listeners.slice()) {
            try {
                returned.push(listener(...args));
            } catch (error) {
                console_.error(error);
            }
        }
        return returned;
    };
    const count = function () { return listeners.length; };
    return { event, fire, count };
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
        else if (typeof answer.pending === "number")
            waiting.set(answer.pending, { resolve, reject });
        else
            resolve(answer.result);
    });
}

// Tells the host something it answers with nothing: said, and forgotten.
function tell(method, args)
{
    try {
        bridge.call(method, JSONStringify(args));
    } catch (error) {
        console_.error(error);
    }
}

// --- Requests ----------------------------------------------------------------------
// The events of webRequest: a listener is added with the requests it is
// for and what it wants to be shown, which the host keeps (ext/Requests.h)
// and tells only that listener of. One added as "blocking" is waited for:
// what it returns — now, or by a promise — is its answer.
const requestListeners = new Map_();
let requestListenersMade = 0;
function requestEvent(name)
{
    const listeners = [];
    requestListeners.set(name, listeners);
    const placeOf = function (callback) {
        for (let i = 0; i < listeners.length; ++i) {
            if (listeners[i].callback === callback)
                return i;
        }
        return -1;
    };
    return {
        addListener(callback, filter, extra) {
            if (typeof callback !== "function")
                throw new TypeError_("webRequest." + name + ".addListener: the listener must be a function");
            if (placeOf(callback) >= 0)
                return;
            const number = ++requestListenersMade;
            const answer = JSONParse(bridge.call("webRequest.listen", JSONStringify({
                event: name,
                listener: number,
                filter: filter !== null && typeof filter === "object" ? filter : {},
                extra: ArrayIsArray(extra) ? extra : [],
            })));
            if (typeof answer.error === "string")
                throw new Error_(answer.error);
            listeners.push({ callback, number });
        },
        removeListener(callback) {
            const at = placeOf(callback);
            if (at < 0)
                return;
            tell("webRequest.unlisten", { event: name, listener: listeners[at].number });
            listeners.splice(at, 1);
        },
        hasListener(callback) { return placeOf(callback) >= 0; },
        hasListeners() { return listeners.length > 0; },
    };
}

function deliverRequest(event)
{
    const listeners = requestListeners.get(event.event);
    let returned;
    if (listeners !== undefined) {
        for (const listener of listeners) {
            if (listener.number !== event.listener)
                continue;
            try {
                returned = listener.callback(event.details);
            } catch (error) {
                console_.error(error);
            }
            break;
        }
    }
    if (event.reply === undefined)
        return;
    const answer = function (response) {
        tell("webRequest.answer", { reply: event.reply, response: response !== null && typeof response === "object" ? response : null });
    };
    if (returned !== null && typeof returned === "object" && typeof returned.then === "function") {
        returned.then(answer, function (error) {
            console_.error(error);
            answer(null);
        });
    } else {
        answer(returned);
    }
}

// --- What the host says ------------------------------------------------------------
// The calls and messages whose answer is still to come, by their number;
// the ports open here; and the events of the API by their names
// ("tabs.onUpdated"), which the host raises by name.
const waiting = new Map_();
const ports = new Map_();
const named = new Map_();

function namedEvent(name)
{
    const made = makeEvent();
    named.set(name, made);
    return made.event;
}

// Until the page has loaded, what arrives that a listener is to hear is
// kept: the scripts that add the listeners may not have run yet. The answer
// to a call is not kept, since a script may be waiting on it to finish
// loading.
let loaded = global.document === undefined || global.document.readyState === "complete";
const early = [];
if (!loaded) {
    global.addEventListener("load", function () {
        loaded = true;
        for (const event of early.splice(0))
            act(event);
    }, { once: true });
}

function heard(text)
{
    const event = JSONParse(text);
    // (A request may be waiting on its listener's answer, and its listener
    // was added by a script that has run.)
    if (!loaded && event.type !== "reply" && event.type !== "storage" && event.type !== "webRequest") {
        early.push(event);
        return;
    }
    act(event);
}

function act(event)
{
    switch (event.type) {
    case "reply": {
        const asked = waiting.get(event.id);
        if (asked === undefined)
            return;
        waiting.delete(event.id);
        if (typeof event.error === "string")
            asked.reject(new Error_(event.error));
        else
            asked.resolve(event.result);
        return;
    }
    case "message":
        deliverMessage(event);
        return;
    case "connect":
        deliverConnect(event);
        return;
    case "port.message": {
        const port = ports.get(event.port);
        if (port !== undefined)
            port.message.fire(event.message, port.face);
        return;
    }
    case "port.disconnect": {
        const port = ports.get(event.port);
        if (port === undefined)
            return;
        ports.delete(event.port);
        port.open = false;
        if (typeof event.error === "string") {
            lastError = { message: event.error };
            lastErrorRead = true; // a port's error is the listener's to look for or not
        }
        try {
            port.disconnected.fire(port.face);
        } finally {
            lastError = undefined;
        }
        return;
    }
    case "storage":
        deliverStorage(event);
        return;
    case "inject":
        runInjected(event);
        return;
    case "webRequest":
        deliverRequest(event);
        return;
    case "event": {
        const raised = named.get(event.name);
        if (raised !== undefined)
            raised.fire(...(ArrayIsArray(event.args) ? event.args : []));
        return;
    }
    }
}
bridge.listen(heard);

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

// --- Scripts the extension sends into a page ---------------------------------------
// What scripting.executeScript (or tabs.executeScript) asked to have run
// here, in the extension's world over the page: each source in turn, as a
// script of its own, and the value of the last — a promise's, once it
// settles — sent back to whoever asked.
function runInjected(event)
{
    let value;
    try {
        for (const source of event.sources)
            value = indirectEval(source);
    } catch (error) {
        tell("scripting.done", { reply: event.reply, to: event.to, error: String(error && error.message !== undefined ? error.message : error) });
        return;
    }
    Promise_.resolve(value).then(function (settled) {
        tell("scripting.done", { reply: event.reply, to: event.to, result: packed(settled) });
    }, function (error) {
        tell("scripting.done", { reply: event.reply, to: event.to, error: String(error && error.message !== undefined ? error.message : error) });
    });
}

// --- Messages and ports ------------------------------------------------------------
const onMessage = makeEvent();
const onConnect = makeEvent();

// A message crosses as JSON: what JSON cannot say (a function, undefined)
// is left out of it, as in both browsers.
function packed(value)
{
    const text = JSONStringify(value);
    return text === undefined ? "null" : text;
}

// A message from another part of the extension: every listener hears it,
// and the first to answer — by sendResponse, now or (having returned true)
// later, or by a promise it returns — answers the sender.
function deliverMessage(event)
{
    const request = event.request;
    if (onMessage.count() === 0) {
        tell("runtime.decline", { request, how: 0 });
        return;
    }
    let answered = false;
    const sendResponse = function (response) {
        if (answered)
            return;
        answered = true;
        tell("runtime.respond", response === undefined ? { request } : { request, response: packed(response) });
    };
    const returned = onMessage.fire(event.message, event.sender, sendResponse);
    if (answered)
        return;
    let later = false;
    for (const value of returned) {
        if (value === true) {
            later = true;
        } else if (value !== null && typeof value === "object" && typeof value.then === "function") {
            later = true;
            value.then(sendResponse, function (error) {
                console_.error(error);
                sendResponse(undefined);
            });
        }
    }
    tell("runtime.decline", { request, how: later ? 2 : 1 });
}

// One end of a port: postMessage, disconnect and its two events.
function makePort(number, name, sender)
{
    const message = makeEvent();
    const disconnected = makeEvent();
    const port = { open: true, message, disconnected, face: undefined };
    const face = {
        name,
        postMessage(value) {
            if (!port.open)
                throw new Error_("Attempting to use a disconnected port object");
            tell("port.post", { port: number, message: packed(value) });
        },
        disconnect() {
            if (!port.open)
                return;
            port.open = false;
            ports.delete(number);
            tell("port.disconnect", { port: number });
        },
        onMessage: message.event,
        onDisconnect: disconnected.event,
    };
    if (sender !== undefined)
        face.sender = sender;
    port.face = face;
    ports.set(number, port);
    return face;
}

function deliverConnect(event)
{
    if (onConnect.count() === 0) {
        tell("port.decline", { port: event.port });
        return;
    }
    const face = makePort(event.port, event.name, event.sender);
    tell("port.accept", { port: event.port });
    onConnect.fire(face);
}

function connect(...args)
{
    // connect(), connect(info) and connect(extensionId, info): only this
    // extension's own parts are there to be reached.
    let info = args.length > 0 && typeof args[args.length - 1] === "object" ? args[args.length - 1] : undefined;
    if (info === null)
        info = undefined;
    const name = info !== undefined && typeof info.name === "string" ? info.name : "";
    const answer = JSONParse(bridge.call("runtime.connect", JSONStringify({ name })));
    if (typeof answer.error === "string")
        throw new Error_(answer.error);
    return makePort(answer.result.port, name);
}

// sendMessage(message), sendMessage(message, options) and
// sendMessage(extensionId, message[, options]).
function sendMessage(...args)
{
    let message = args[0];
    if (args.length >= 2 && typeof args[0] === "string" && (args.length >= 3 || args[0] === id))
        message = args[1];
    return ask("runtime.sendMessage", { message: packed(message) });
}

// --- runtime -----------------------------------------------------------------------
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
        return ask("tabs.create", { props: { url: urlOf(path) } }).then(function () {});
    }),
    setUninstallURL: method(function () {}),
    reload() { global.location.reload(); },
    sendMessage: method(sendMessage),
    connect,
    connectNative() { throw new Error_("runtime.connectNative is not supported yet."); },
    sendNativeMessage: unsupported("runtime.sendNativeMessage"),
    onMessage: onMessage.event,
    onMessageExternal: makeEvent().event,
    onConnect: onConnect.event,
    onConnectExternal: makeEvent().event,
    onInstalled: namedEvent("runtime.onInstalled"),
    onStartup: namedEvent("runtime.onStartup"),
    onSuspend: namedEvent("runtime.onSuspend"),
    onSuspendCanceled: namedEvent("runtime.onSuspendCanceled"),
    onUpdateAvailable: namedEvent("runtime.onUpdateAvailable"),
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

// A change to the extension's storage, made by any part of it: told to
// the area's listeners and to storage.onChanged, here as everywhere else.
const areaChanged = {};
function deliverStorage(event)
{
    const changes = {};
    for (const key of ObjectKeys(event.changes)) {
        const change = {};
        const was = event.changes[key].old;
        const is = event.changes[key].new;
        if (was !== null)
            change.oldValue = JSONParse(was);
        if (is !== null)
            change.newValue = JSONParse(is);
        changes[key] = change;
    }
    const area = areaChanged[event.area];
    if (area !== undefined)
        area.fire(changes, event.area);
    storageChanged.fire(changes, event.area);
}

function makeArea(area)
{
    const changed = makeEvent();
    areaChanged[area] = changed;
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
            for (const key of ObjectKeys(items)) {
                const text = JSONStringify(items[key]);
                if (text === undefined)
                    continue; // a function, or undefined: nothing to store
                list.push([key, text]);
            }
            return ask("storage.set", { area, items: list }).then(function () {});
        }),
        remove: method(function (keys) {
            return ask("storage.remove", { area, keys: namesOf(keys, "remove") }).then(function () {});
        }),
        clear: method(function () {
            return ask("storage.clear", { area }).then(function () {});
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

// --- tabs, windows -----------------------------------------------------------------
// The shell's to answer: each goes to it and comes back as a reply.
function orUndefined(value)
{
    return value === null ? undefined : value;
}

// (tabId, properties) with the tab left out: (undefined, properties).
function tabAndProperties(first, second)
{
    if (first !== null && typeof first === "object")
        return { tab: undefined, props: first };
    return { tab: first === null ? undefined : first, props: second === null || second === undefined ? {} : second };
}

const tabs = {
    query: method(function (info) { return ask("tabs.query", { query: info === null || info === undefined ? {} : info }); }),
    get: method(function (tabId) { return ask("tabs.get", { tab: tabId }); }),
    getCurrent: method(function () { return ask("tabs.getCurrent").then(orUndefined); }),
    create: method(function (props) { return ask("tabs.create", { props: props === null || props === undefined ? {} : props }); }),
    update: method(function (first, second) { return ask("tabs.update", tabAndProperties(first, second)); }),
    reload: method(function (first, second) { return ask("tabs.reload", tabAndProperties(first, second)).then(function () {}); }),
    remove: method(function (ids) { return ask("tabs.remove", { tabs: ArrayIsArray(ids) ? ids : [ids] }).then(function () {}); }),
    duplicate: method(function (tabId) { return ask("tabs.duplicate", { tab: tabId }); }),
    // To the extension's scripts in that tab's page.
    sendMessage: method(function (tabId, message, options) {
        const frame = options !== null && typeof options === "object" && typeof options.frameId === "number" ? options.frameId : -1;
        return ask("tabs.sendMessage", { tab: tabId, frame, message: packed(message) });
    }),
    connect(tabId, info) {
        const name = info !== null && typeof info === "object" && typeof info.name === "string" ? info.name : "";
        const frame = info !== null && typeof info === "object" && typeof info.frameId === "number" ? info.frameId : -1;
        const answer = JSONParse(bridge.call("tabs.connect", JSONStringify({ tab: tabId, frame, name })));
        if (typeof answer.error === "string")
            throw new Error_(answer.error);
        return makePort(answer.result.port, name);
    },
    onCreated: namedEvent("tabs.onCreated"),
    onUpdated: namedEvent("tabs.onUpdated"),
    onRemoved: namedEvent("tabs.onRemoved"),
    onActivated: namedEvent("tabs.onActivated"),
    onHighlighted: makeEvent().event,
    onMoved: makeEvent().event,
    onReplaced: makeEvent().event,
    onAttached: makeEvent().event,
    onDetached: makeEvent().event,
    onZoomChange: makeEvent().event,
    TAB_ID_NONE: -1,
};

const windows = {
    get: method(function (windowId, info) { return ask("windows.get", { window: windowId, info: info === undefined ? null : info }); }),
    getCurrent: method(function (info) { return ask("windows.get", { window: -2, info: info === undefined ? null : info }); }),
    getLastFocused: method(function (info) { return ask("windows.get", { window: -2, info: info === undefined ? null : info }); }),
    getAll: method(function (info) { return ask("windows.getAll", { info: info === undefined ? null : info }); }),
    create: method(function (props) { return ask("windows.create", { props: props === null || props === undefined ? {} : props }); }),
    update: method(function (windowId) { return ask("windows.get", { window: windowId, info: null }); }),
    remove: unsupported("windows.remove"),
    onCreated: makeEvent().event,
    onRemoved: makeEvent().event,
    onFocusChanged: makeEvent().event,
    WINDOW_ID_NONE: -1,
    WINDOW_ID_CURRENT: -2,
};

// --- scripting, and the tabs methods that came before it ---------------------------
// A function is sent as its text, called with its arguments; a file by its
// path in the package.
function injection(tab, details, css)
{
    const asked = { tab: tab === null ? undefined : tab, world: details.world === "MAIN" ? "MAIN" : "ISOLATED" };
    const files = ArrayIsArray(details.files) ? details.files : typeof details.file === "string" ? [details.file] : [];
    if (css) {
        asked.cssFiles = files;
        if (typeof details.css === "string" || typeof details.code === "string")
            asked.css = [typeof details.css === "string" ? details.css : details.code];
    } else {
        asked.files = files;
        if (typeof details.func === "function" || typeof details.function === "function") {
            const called = typeof details.func === "function" ? details.func : details.function;
            asked.code = "(" + String(called) + ")(..." + packed(ArrayIsArray(details.args) ? details.args : []) + ")";
        } else if (typeof details.code === "string") {
            asked.code = details.code;
        }
    }
    return ask("scripting.execute", asked);
}

function targetTab(details)
{
    if (details === null || typeof details !== "object" || details.target === null || typeof details.target !== "object")
        throw new TypeError_("scripting: the details name no target");
    return details.target.tabId;
}

const scripting = {
    executeScript: method(function (details) {
        return injection(targetTab(details), details, false).then(function (result) { return [{ frameId: 0, result: orUndefined(result) }]; });
    }),
    insertCSS: method(function (details) { return injection(targetTab(details), details, true).then(function () {}); }),
    // What was put on a page stays until the page goes.
    removeCSS: method(function () {}),
    getRegisteredContentScripts: method(function () { return []; }),
    registerContentScripts: unsupported("scripting.registerContentScripts"),
    updateContentScripts: unsupported("scripting.updateContentScripts"),
    unregisterContentScripts: method(function () {}),
};
tabs.executeScript = method(function (first, second) {
    const given = tabAndProperties(first, second);
    return injection(given.tab, given.props, false).then(function (result) { return [orUndefined(result)]; });
});
tabs.insertCSS = method(function (first, second) {
    const given = tabAndProperties(first, second);
    return injection(given.tab, given.props, true).then(function () {});
});
tabs.removeCSS = method(function () {});

// --- alarms ------------------------------------------------------------------------
// Kept by the page that set them, which for a background is as long as the
// extension is on.
const alarmFired = makeEvent();
const alarmsSet = new Map_();
function alarmAsTold(alarm)
{
    const told = { name: alarm.name, scheduledTime: alarm.at };
    if (alarm.period !== undefined)
        told.periodInMinutes = alarm.period;
    return told;
}
function armAlarm(alarm)
{
    alarm.timer = setTimeout_(function () {
        if (alarmsSet.get(alarm.name) !== alarm)
            return;
        const told = alarmAsTold(alarm);
        if (alarm.period !== undefined) {
            alarm.at += alarm.period * 60000;
            armAlarm(alarm);
        } else {
            alarmsSet.delete(alarm.name);
        }
        alarmFired.fire(told);
    }, Math.max(0, alarm.at - DateNow()));
}
function dropAlarm(name)
{
    const alarm = alarmsSet.get(name);
    if (alarm === undefined)
        return false;
    clearTimeout_(alarm.timer);
    alarmsSet.delete(name);
    return true;
}
const alarms = {
    create(first, second) {
        const name = typeof first === "string" ? first : "";
        const info = typeof first === "string" ? second : first;
        if (info === null || typeof info !== "object")
            throw new TypeError_("alarms.create: the alarm has no time");
        dropAlarm(name);
        const alarm = { name, at: DateNow(), period: typeof info.periodInMinutes === "number" ? info.periodInMinutes : undefined, timer: undefined };
        if (typeof info.when === "number")
            alarm.at = info.when;
        else if (typeof info.delayInMinutes === "number")
            alarm.at += info.delayInMinutes * 60000;
        else if (alarm.period !== undefined)
            alarm.at += alarm.period * 60000;
        alarmsSet.set(name, alarm);
        armAlarm(alarm);
        return Promise_.resolve();
    },
    get: method(function (name) {
        const alarm = alarmsSet.get(typeof name === "string" ? name : "");
        return alarm === undefined ? undefined : alarmAsTold(alarm);
    }),
    getAll: method(function () { return Array.from(alarmsSet.values(), alarmAsTold); }),
    clear: method(function (name) { return dropAlarm(typeof name === "string" ? name : ""); }),
    clearAll: method(function () {
        const any = alarmsSet.size > 0;
        for (const name of Array.from(alarmsSet.keys()))
            dropAlarm(name);
        return any;
    }),
    onAlarm: alarmFired.event,
};

// --- action ------------------------------------------------------------------------
// The extension's button on the toolbar, under the three names the two
// manifest versions give it.
function buttonCall(name)
{
    return method(function (details) {
        return ask("action." + name, { details: details === null || details === undefined ? {} : details });
    });
}
const action = { onClicked: namedEvent("action.onClicked") };
for (const name of ["setTitle", "getTitle", "setBadgeText", "getBadgeText", "setBadgeBackgroundColor", "getBadgeBackgroundColor",
    "setBadgeTextColor", "setPopup", "getPopup", "setIcon", "openPopup"])
    action[name] = buttonCall(name);
// enable(tabId), disable(tabId), isEnabled(tabId): the tab is their one argument.
for (const name of ["enable", "disable", "isEnabled"]) {
    action[name] = method(function (tabId) {
        return ask("action." + name, { details: typeof tabId === "number" ? { tabId } : {} });
    });
}
const pageAction = ObjectAssign({}, action, {
    show: action.enable,
    hide: action.disable,
});

// --- What is asked for and not built yet -------------------------------------------
// A namespace the manifest asks for by permission is there, as it is in
// both browsers, so that a background that adds its listeners as it starts
// does start. Its events are never raised; what it could only do by lying
// fails and says so.
function asksFor(name)
{
    const from = manifest();
    const among = function (list) { return ArrayIsArray(list) && list.indexOf(name) >= 0; };
    return among(from.permissions) || among(from.optional_permissions);
}
function silentEvents(names)
{
    const out = {};
    for (const name of names)
        out[name] = makeEvent().event;
    return out;
}
const waiting_namespaces = {};
if (asksFor("webRequest")) {
    const requests = {
        MAX_HANDLER_BEHAVIOR_CHANGED_CALLS_PER_10_MINUTES: 20,
        // (Nothing here is remembered of a request once it is over.)
        handlerBehaviorChanged: method(function () {}),
    };
    for (const name of ["onBeforeRequest", "onBeforeSendHeaders", "onSendHeaders", "onHeadersReceived", "onResponseStarted", "onBeforeRedirect",
        "onCompleted", "onErrorOccurred"])
        requests[name] = requestEvent(name);
    // Never raised: no request asks an extension for a name and password,
    // and none of its answers is passed over.
    ObjectAssign(requests, silentEvents(["onAuthRequired", "onActionIgnored"]));
    waiting_namespaces.webRequest = requests;
}
if (asksFor("declarativeNetRequest") || asksFor("declarativeNetRequestWithHostAccess")) {
    // The rules are kept and matched by the host (ext/Requests.h): each
    // call names what is asked and is answered there.
    const rulesCall = function (name, key) {
        return method(function (given) {
            const args = {};
            args[key] = given === undefined ? null : given;
            return ask("declarativeNetRequest." + name, args);
        });
    };
    const settled = function (name, key) {
        const call = rulesCall(name, key);
        return method(function (given) { return call(given).then(function () {}); });
    };
    waiting_namespaces.declarativeNetRequest = ObjectAssign(silentEvents(["onRuleMatchedDebug"]), {
        MAX_NUMBER_OF_DYNAMIC_RULES: 30000,
        MAX_NUMBER_OF_UNSAFE_DYNAMIC_RULES: 5000,
        MAX_NUMBER_OF_SESSION_RULES: 5000,
        MAX_NUMBER_OF_UNSAFE_SESSION_RULES: 5000,
        MAX_NUMBER_OF_REGEX_RULES: 1000,
        MAX_NUMBER_OF_STATIC_RULESETS: 100,
        MAX_NUMBER_OF_ENABLED_STATIC_RULESETS: 50,
        GUARANTEED_MINIMUM_STATIC_RULES: 30000,
        GETMATCHEDRULES_QUOTA_INTERVAL: 10,
        MAX_GETMATCHEDRULES_CALLS_PER_INTERVAL: 20,
        DYNAMIC_RULESET_ID: "_dynamic",
        SESSION_RULESET_ID: "_session",
        getDynamicRules: rulesCall("getDynamicRules", "filter"),
        getSessionRules: rulesCall("getSessionRules", "filter"),
        updateDynamicRules: settled("updateDynamicRules", "options"),
        updateSessionRules: settled("updateSessionRules", "options"),
        getEnabledRulesets: rulesCall("getEnabledRulesets", "options"),
        updateEnabledRulesets: settled("updateEnabledRulesets", "options"),
        updateStaticRules: settled("updateStaticRules", "options"),
        getDisabledRuleIds: rulesCall("getDisabledRuleIds", "options"),
        getAvailableStaticRuleCount: rulesCall("getAvailableStaticRuleCount", "options"),
        isRegexSupported: rulesCall("isRegexSupported", "options"),
        getMatchedRules: rulesCall("getMatchedRules", "filter"),
        setExtensionActionOptions: settled("setExtensionActionOptions", "options"),
        testMatchOutcome: rulesCall("testMatchOutcome", "request"),
    });
}
if (asksFor("webNavigation")) {
    // A tab's own document is told of as it goes to an address and as it
    // finishes loading there; a frame's is not yet, nor can the frames of
    // a tab be asked for.
    waiting_namespaces.webNavigation = ObjectAssign(silentEvents(["onErrorOccurred", "onCreatedNavigationTarget", "onHistoryStateUpdated",
        "onReferenceFragmentUpdated", "onTabReplaced"]), {
        onBeforeNavigate: namedEvent("webNavigation.onBeforeNavigate"),
        onCommitted: namedEvent("webNavigation.onCommitted"),
        onDOMContentLoaded: namedEvent("webNavigation.onDOMContentLoaded"),
        onCompleted: namedEvent("webNavigation.onCompleted"),
        getFrame: unsupported("webNavigation.getFrame"),
        getAllFrames: unsupported("webNavigation.getAllFrames"),
    });
}
if (asksFor("contextMenus") || asksFor("menus")) {
    // Its entries are taken and shown nowhere yet.
    let made = 0;
    const menus = ObjectAssign(silentEvents(["onClicked", "onShown", "onHidden"]), {
        create(properties, callback) {
            const given = properties !== null && typeof properties === "object" ? properties.id : undefined;
            if (typeof callback === "function")
                queueMicrotask_(callback);
            return given !== undefined ? given : ++made;
        },
        update: method(function () {}),
        remove: method(function () {}),
        removeAll: method(function () {}),
        refresh: method(function () {}),
        ACTION_MENU_TOP_LEVEL_LIMIT: 6,
    });
    waiting_namespaces.contextMenus = menus;
    waiting_namespaces.menus = menus;
}
if (manifest().commands !== undefined) {
    // The commands the manifest names, each with the shortcut it suggests
    // for this system; a shortcut pressed is told by the shell.
    const system = /Win/.test(global.navigator.platform) ? "windows" : /Mac/.test(global.navigator.platform) ? "mac" : "linux";
    waiting_namespaces.commands = {
        onCommand: namedEvent("commands.onCommand"),
        onChanged: makeEvent().event,
        getAll: method(function () {
            const named = manifest().commands;
            const all = [];
            for (const name of ObjectKeys(named)) {
                const entry = named[name] !== null && typeof named[name] === "object" ? named[name] : {};
                const keys = entry.suggested_key !== null && typeof entry.suggested_key === "object" ? entry.suggested_key : {};
                const shortcut = typeof keys[system] === "string" ? keys[system] : typeof keys.default === "string" ? keys.default : "";
                all.push({ name, description: typeof entry.description === "string" ? entry.description : "", shortcut });
            }
            return all;
        }),
    };
}
if (asksFor("notifications")) {
    waiting_namespaces.notifications = ObjectAssign(silentEvents(["onClicked", "onClosed", "onButtonClicked", "onShown"]), {
        create: unsupported("notifications.create"),
        clear: method(function () { return false; }),
        getAll: method(function () { return {}; }),
    });
}
if (asksFor("cookies")) {
    // Read and written in the jars the loader keeps (ext/Api.cpp).
    const cookieCall = function (name) {
        return method(function (details) {
            return ask("cookies." + name, { details: details === undefined || details === null ? {} : details });
        });
    };
    waiting_namespaces.cookies = ObjectAssign(silentEvents(["onChanged"]), {
        get: cookieCall("get"),
        getAll: cookieCall("getAll"),
        set: cookieCall("set"),
        remove: cookieCall("remove"),
        getAllCookieStores: cookieCall("getAllCookieStores"),
    });
}
if (asksFor("idle")) {
    waiting_namespaces.idle = ObjectAssign(silentEvents(["onStateChanged"]), {
        queryState: method(function () { return "active"; }),
        setDetectionInterval() {},
    });
}

// A script in a page of the web has the part of the API both stores give
// one: messages to its extension, its storage and its words.
const api = bridge.content
    ? { runtime, i18n, storage, extension: { getURL: urlOf, inIncognitoContext: bridge.privateTab } }
    : { runtime, i18n, storage, permissions, extension, tabs, windows, action, browserAction: action, pageAction, scripting, alarms };
if (!bridge.content)
    ObjectAssign(api, waiting_namespaces);
if (bridge.content) {
    for (const name of ["getPlatformInfo", "getBrowserInfo", "openOptionsPage", "setUninstallURL", "reload", "connectNative", "sendNativeMessage",
        "onInstalled", "onStartup", "onSuspend", "onSuspendCanceled", "onUpdateAvailable", "onConnectExternal", "onMessageExternal"])
        delete runtime[name];
}
// A service worker's script runs here in a page: what such a script has
// that a page has not is given to it. importScripts fetches and runs each
// script, in order, before it returns; the worker is installed and
// activated as soon as its scripts have run.
if (bridge.serviceWorker) {
    const workerAddress = urlOf(String(manifest().background.service_worker));
    const define = function (name, value) {
        ObjectDefineProperty(global, name, { value, writable: true, enumerable: false, configurable: true });
    };
    define("importScripts", function importScripts(...addresses) {
        for (const address of addresses)
            bridge.run(new URL_(String(address), workerAddress).href);
    });
    define("skipWaiting", function skipWaiting() { return Promise_.resolve(); });
    define("clients", {
        claim() { return Promise_.resolve(); },
        matchAll() { return Promise_.resolve([]); },
        get() { return Promise_.resolve(undefined); },
        openWindow(address) { return ask("tabs.create", { props: { url: String(address) } }).then(function () { return null; }); },
    });
    define("registration", { scope: base, active: null, installing: null, waiting: null, update() { return Promise_.resolve(); } });
    global.addEventListener("load", function () {
        for (const name of ["install", "activate"]) {
            const event = new Event_(name);
            event.waitUntil = function () {};
            global.dispatchEvent(event);
        }
    }, { once: true });
}

ObjectDefineProperty(global, "chrome", { value: api, writable: true, enumerable: false, configurable: true });
ObjectDefineProperty(global, "browser", { value: api, writable: true, enumerable: false, configurable: true });
})
