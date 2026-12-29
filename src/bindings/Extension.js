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
const ObjectGetOwnPropertyDescriptor = Object.getOwnPropertyDescriptor;
const ObjectAssign = Object.assign;
const ArrayIsArray = Array.isArray;
const Map_ = Map;
const Set_ = Set;
const Proxy_ = Proxy;
const ReflectGet = Reflect.get;
const ObjectIsFrozen = Object.isFrozen;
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
            // (Added as "asyncBlocking", a listener answers by calling
            // what it is handed after the details, in its own time.)
            listeners.push({ callback, number, later: ArrayIsArray(extra) && extra.indexOf("asyncBlocking") >= 0 });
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
    let answered = false;
    // (Said once: a listener that answers twice is heard the first time.)
    const answer = function (response) {
        if (answered || event.reply === undefined)
            return;
        answered = true;
        tell("webRequest.answer", { reply: event.reply, response: response !== null && typeof response === "object" ? response : null });
    };
    let later = false;
    if (listeners !== undefined) {
        for (const listener of listeners) {
            if (listener.number !== event.listener)
                continue;
            later = listener.later === true && event.reply !== undefined;
            try {
                returned = later ? listener.callback(event.details, answer) : listener.callback(event.details);
            } catch (error) {
                console_.error(error);
                later = false; // it will not answer now: no answer is its answer
            }
            break;
        }
    }
    if (event.reply === undefined)
        return;
    // One that answers in its own time is waited for through what it was
    // handed; what it returned meanwhile says nothing, unless it is a
    // promise, which is its answer as well as any.
    if (later && !(returned !== null && typeof returned === "object" && typeof returned.then === "function"))
        return;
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
// A promise's outcome handed to a callback: its value, or nothing with
// runtime.lastError set while the callback runs — which, when the callback
// does not look at it, is said on the console.
function callBack(promise, callback)
{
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
}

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
        callBack(promise, callback);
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
const messageHeard = makeEvent();
const connectHeard = makeEvent();
const onMessage = messageHeard;
const onConnect = connectHeard;
// What a user script sends (userScripts) is heard apart from what the
// extension's own scripts send: the sender says which it is.
const onUserScriptMessage = makeEvent();
const onUserScriptConnect = makeEvent();
function heardBy(event, own, users)
{
    if (event.sender !== null && typeof event.sender === "object" && event.sender.userScript === true) {
        delete event.sender.userScript;
        return users;
    }
    return own;
}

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
    const onMessage = heardBy(event, messageHeard, onUserScriptMessage);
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
    const onConnect = heardBy(event, connectHeard, onUserScriptConnect);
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
let refusedPorts = 0;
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
    // A program on the computer that the extension's maker installed
    // beside it (ext/NativeHosts.h): a port to it for as long as both keep
    // it open, or one message and its one answer.
    connectNative(name) {
        const answer = JSONParse(bridge.call("runtime.connectNative", JSONStringify({ name: String(name) })));
        if (typeof answer.error === "string") {
            // As both browsers have it, a host that is not to be had is a
            // port that closes at once with the reason.
            const number = -(++refusedPorts);
            const port = makePort(number, String(name));
            const reason = answer.error;
            queueMicrotask_(function () { act({ type: "port.disconnect", port: number, error: reason }); });
            return port;
        }
        return makePort(answer.result.port, String(name));
    },
    sendNativeMessage: method(function (name, message) {
        return ask("runtime.sendNativeMessage", { name: String(name), message: packed(message) });
    }),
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
        getKeys: method(function () {
            return ask("storage.get", { area, keys: null }).then(function (found) { return ObjectKeys(found); });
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

// Whether a host pattern the extension has gives everything another asks
// for: the same scheme or every web scheme, the same host or one above it.
// (A host permission is for a site: its paths are not compared.)
function covers(granted, wanted)
{
    if (granted === wanted || granted === "<all_urls>")
        return true;
    const parts = function (pattern) {
        const found = /^(\*|[a-z][a-z0-9+.-]*):\/\/([^/]*)/i.exec(String(pattern));
        return found === null ? null : { scheme: found[1].toLowerCase(), host: found[2].toLowerCase() };
    };
    const has = parts(granted);
    const asks = parts(wanted);
    if (has === null || asks === null)
        return false;
    if (has.scheme !== asks.scheme && !(has.scheme === "*" && (asks.scheme === "http" || asks.scheme === "https")))
        return false;
    if (has.host === "*" || has.host === asks.host)
        return true;
    if (has.host.indexOf("*.") !== 0)
        return false;
    const base = has.host.slice(2);
    const asked = asks.host.indexOf("*.") === 0 ? asks.host.slice(2) : asks.host;
    return asked === base || asked.slice(-(base.length + 1)) === "." + base;
}

const permissions = {
    getAll: method(declared),
    contains: method(function (wanted) {
        const have = declared();
        if (wanted === null || typeof wanted !== "object")
            return false;
        const names = ArrayIsArray(wanted.permissions) ? wanted.permissions : [];
        const origins = ArrayIsArray(wanted.origins) ? wanted.origins : [];
        return names.every(function (name) { return have.permissions.indexOf(name) >= 0; })
            && origins.every(function (origin) { return have.origins.some(function (held) { return covers(held, origin); }); });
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
    // Content scripts registered while the extension runs (ext/Scripts.h):
    // for the documents loaded from then on.
    getRegisteredContentScripts: method(function (filter) {
        return ask("scripting.getRegisteredContentScripts", { filter: filter === undefined ? null : filter });
    }),
    registerContentScripts: method(function (scripts) { return ask("scripting.registerContentScripts", { scripts }).then(function () {}); }),
    updateContentScripts: method(function (scripts) { return ask("scripting.updateContentScripts", { scripts }).then(function () {}); }),
    unregisterContentScripts: method(function (filter) {
        return ask("scripting.unregisterContentScripts", { filter: filter === undefined ? null : filter }).then(function () {});
    }),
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
    // (onAuthRequired is raised when a proxy asks to be signed in to; a
    // site that asks is not told of here yet.)
    for (const name of ["onBeforeRequest", "onBeforeSendHeaders", "onSendHeaders", "onHeadersReceived", "onAuthRequired", "onResponseStarted",
        "onBeforeRedirect", "onCompleted", "onErrorOccurred"])
        requests[name] = requestEvent(name);
    // Never raised: none of an extension's answers is passed over.
    ObjectAssign(requests, silentEvents(["onActionIgnored"]));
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
    // A tab's own document, and each of its frames', is told of as it goes
    // to an address and as it finishes loading there. The frames a tab's
    // page has are the page's to tell.
    waiting_namespaces.webNavigation = ObjectAssign(silentEvents(["onErrorOccurred", "onCreatedNavigationTarget", "onHistoryStateUpdated",
        "onReferenceFragmentUpdated", "onTabReplaced"]), {
        onBeforeNavigate: namedEvent("webNavigation.onBeforeNavigate"),
        onCommitted: namedEvent("webNavigation.onCommitted"),
        onDOMContentLoaded: namedEvent("webNavigation.onDOMContentLoaded"),
        onCompleted: namedEvent("webNavigation.onCompleted"),
        getFrame: method(function (details) {
            const asked = details !== null && typeof details === "object" ? details : {};
            return ask("webNavigation.getFrame", { tab: asked.tabId, frame: typeof asked.frameId === "number" ? asked.frameId : 0 });
        }),
        getAllFrames: method(function (details) {
            return ask("webNavigation.getAllFrames", { tab: details !== null && typeof details === "object" ? details.tabId : undefined });
        }),
    });
}
if (asksFor("contextMenus") || asksFor("menus")) {
    // The entries the extension adds to the menu a right-click opens are
    // kept by the host (ext/Menus.h), which shows the ones that belong and
    // tells of the one chosen. An entry made with a function of its own
    // (by a page that stays) has it called here, before the listeners.
    let made = 0;
    const handlers = new Map_();
    const chosen = makeEvent();
    named.set("contextMenus.onClicked", chosen);
    chosen.event.addListener(function (info, tab) {
        const handler = handlers.get(info.menuItemId);
        if (handler !== undefined)
            handler(info, tab);
    });
    const sent = function (properties) {
        const out = ObjectAssign({}, properties);
        delete out.onclick;
        return out;
    };
    const menus = ObjectAssign(silentEvents(["onShown", "onHidden"]), {
        onClicked: chosen.event,
        // create answers with the entry's name at once; what went wrong is
        // the callback's to find in runtime.lastError.
        create(properties, callback) {
            const given = properties !== null && typeof properties === "object" ? properties : {};
            const name = given.id !== undefined ? given.id : ++made;
            if (typeof given.onclick === "function")
                handlers.set(name, given.onclick);
            const done = ask("contextMenus.create", { properties: ObjectAssign(sent(given), { id: name }) }).then(function () {});
            callBack(done, typeof callback === "function" ? callback : function () {});
            return name;
        },
        update: method(function (name, properties) {
            const given = properties !== null && typeof properties === "object" ? properties : {};
            return ask("contextMenus.update", { id: name, properties: sent(given) }).then(function () {
                if (typeof given.onclick === "function")
                    handlers.set(name, given.onclick);
                else if (given.onclick === null)
                    handlers.delete(name);
            });
        }),
        remove: method(function (name) {
            return ask("contextMenus.remove", { id: name }).then(function () { handlers.delete(name); });
        }),
        removeAll: method(function () {
            return ask("contextMenus.removeAll").then(function () { handlers.clear(); });
        }),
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
    // The extension's own notices, shown by the desktop under its name. A
    // notice has no buttons here, so the event for one pressed is never raised.
    let made = 0;
    waiting_namespaces.notifications = ObjectAssign(silentEvents(["onButtonClicked"]), {
        // create(options) and create(name, options): a notice with no name
        // is given one, which is the answer.
        create: method(function (first, second) {
            const named = typeof first === "string";
            const name = named && first !== "" ? first : "notice-" + DateNow() + "-" + (++made);
            const options = named ? second : first;
            return ask("notifications.create", { id: name, options: options === null || options === undefined ? {} : options });
        }),
        update: method(function (name, options) {
            return ask("notifications.update", { id: String(name), options: options === null || options === undefined ? {} : options });
        }),
        clear: method(function (name) { return ask("notifications.clear", { id: String(name) }); }),
        getAll: method(function () { return ask("notifications.getAll"); }),
        onClicked: namedEvent("notifications.onClicked"),
        onClosed: namedEvent("notifications.onClosed"),
        onShown: namedEvent("notifications.onShown"),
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

// --- The names with fixed values ---------------------------------------------------
// Both browsers give each namespace the values its calls take, by name, and
// scripts read them as they start (the kinds of request a listener is for,
// the reasons a background is told it was installed).
const gecko = base.indexOf("moz-extension:") === 0;
function names(...values)
{
    const out = {};
    for (const value of values)
        out[value.replace(/([a-z])([A-Z])/g, "$1_$2").replace(/-/g, "_").toUpperCase()] = value;
    return ObjectFreeze(out);
}
const requestKinds = ["main_frame", "sub_frame", "stylesheet", "script", "image", "font", "object", "xmlhttprequest", "ping", "csp_report",
    "media", "websocket", "webbundle", "other"];
const geckoRequestKinds = ["main_frame", "sub_frame", "stylesheet", "script", "image", "font", "object", "xmlhttprequest", "ping", "csp_report",
    "media", "websocket", "beacon", "imageset", "object_subrequest", "speculative", "web_manifest", "xml_dtd", "xslt", "json", "other"];
ObjectAssign(runtime, {
    OnInstalledReason: names("install", "update", "chrome_update", "shared_module_update"),
    OnRestartRequiredReason: names("app_update", "os_update", "periodic"),
    PlatformArch: ObjectFreeze({ ARM: "arm", ARM64: "arm64", X86_32: "x86-32", X86_64: "x86-64", MIPS: "mips", MIPS64: "mips64", RISCV64: "riscv64" }),
    PlatformNaclArch: ObjectFreeze({ ARM: "arm", X86_32: "x86-32", X86_64: "x86-64", MIPS: "mips", MIPS64: "mips64" }),
    PlatformOs: names("mac", "win", "android", "cros", "linux", "openbsd", "fuchsia"),
    RequestUpdateCheckStatus: names("throttled", "no_update", "update_available"),
    ContextType: ObjectFreeze({ TAB: "TAB", POPUP: "POPUP", BACKGROUND: "BACKGROUND", OFFSCREEN_DOCUMENT: "OFFSCREEN_DOCUMENT",
        SIDE_PANEL: "SIDE_PANEL", DEVELOPER_TOOLS: "DEVELOPER_TOOLS" }),
    // Updates are looked for by the browser, when it does; an extension's
    // asking finds none. (Its callback is handed the status alone.)
    requestUpdateCheck(callback) {
        if (typeof callback === "function") {
            queueMicrotask_(function () { callback("no_update"); });
            return undefined;
        }
        return Promise_.resolve({ status: "no_update" });
    },
    getContexts: method(function (filter) { return ask("runtime.getContexts", { filter: filter === undefined ? null : filter }); }),
    onRestartRequired: makeEvent().event,
    onBrowserUpdateAvailable: makeEvent().event,
});
ObjectAssign(tabs, {
    TabStatus: names("unloaded", "loading", "complete"),
    MutedInfoReason: names("user", "capture", "extension"),
    WindowType: names("normal", "popup", "panel", "app", "devtools"),
    ZoomSettingsMode: names("automatic", "manual", "disabled"),
    ZoomSettingsScope: names("per-origin", "per-tab"),
    MAX_CAPTURE_VISIBLE_TAB_CALLS_PER_SECOND: 2,
    TAB_INDEX_NONE: -1,
    // A picture of the page in front, as the address of a PNG. (A PNG
    // whichever format is asked for: nothing here writes another.)
    captureVisibleTab: method(function (first, second) {
        const options = first !== null && typeof first === "object" ? first : second;
        return ask("tabs.captureVisibleTab", { options: options === null || options === undefined ? {} : options });
    }),
    captureTab: method(function (tabId, options) {
        return ask("tabs.captureVisibleTab", { tab: typeof tabId === "number" ? tabId : undefined,
            options: options === null || options === undefined ? {} : options });
    }),
    // The language a page says it is written in (its root element's
    // `lang`); "und" for a page that does not say, or that the extension
    // may not look into. (Nothing here reads the text to tell.)
    detectLanguage: method(function (tabId) {
        return ask("scripting.execute", { tab: typeof tabId === "number" ? tabId : undefined, world: "ISOLATED", files: [],
            code: "document.documentElement ? document.documentElement.lang : ''" }).then(function (said) {
            return typeof said === "string" && said !== "" ? said : "und";
        }, function () { return "und"; });
    }),
    // Zoom is kept for each site by the browser, as these say.
    getZoomSettings: method(function () { return { mode: "automatic", scope: "per-origin", defaultZoomFactor: 1 }; }),
    setZoomSettings: method(function (first, second) {
        const wanted = second !== undefined ? second : first;
        if (wanted !== null && typeof wanted === "object" && ((wanted.mode !== undefined && wanted.mode !== "automatic")
            || (wanted.scope !== undefined && wanted.scope !== "per-origin")))
            return Promise_.reject(new Error_("This browser keeps zoom for each site, and no other way."));
        return undefined;
    }),
});
ObjectAssign(windows, {
    WindowType: names("normal", "popup", "panel", "app", "devtools"),
    WindowState: names("normal", "minimized", "maximized", "fullscreen", "locked-fullscreen"),
    CreateType: names("normal", "popup", "panel"),
});
ObjectAssign(scripting, {
    ExecutionWorld: names("ISOLATED", "MAIN"),
    StyleOrigin: names("AUTHOR", "USER"),
});
storage.AccessLevel = names("TRUSTED_CONTEXTS", "TRUSTED_AND_UNTRUSTED_CONTEXTS");
ObjectAssign(extension, { ViewType: names("tab", "popup") });
ObjectAssign(action, {
    // The button is always on the toolbar here: there is nowhere to tuck it.
    getUserSettings: method(function () { return { isOnToolbar: true }; }),
    onUserSettingsChanged: makeEvent().event,
});
ObjectAssign(pageAction, { getUserSettings: action.getUserSettings, onUserSettingsChanged: action.onUserSettingsChanged });
if (waiting_namespaces.webRequest !== undefined) {
    const extra = gecko ? [] : ["extraHeaders"];
    ObjectAssign(waiting_namespaces.webRequest, {
        ResourceType: names(...(gecko ? geckoRequestKinds : requestKinds)),
        OnBeforeRequestOptions: names("blocking", "requestBody", ...extra),
        OnBeforeSendHeadersOptions: names("requestHeaders", "blocking", ...extra),
        OnSendHeadersOptions: names("requestHeaders", ...extra),
        OnHeadersReceivedOptions: names("blocking", "responseHeaders", ...extra),
        OnAuthRequiredOptions: names("responseHeaders", "blocking", "asyncBlocking", ...extra),
        OnResponseStartedOptions: names("responseHeaders", ...extra),
        OnBeforeRedirectOptions: names("responseHeaders", ...extra),
        OnCompletedOptions: names("responseHeaders", ...extra),
        OnErrorOccurredOptions: names(...extra),
        IgnoredActionType: names("redirect", "request_headers", "response_headers", "auth_credentials"),
    });
}
if (waiting_namespaces.declarativeNetRequest !== undefined) {
    ObjectAssign(waiting_namespaces.declarativeNetRequest, {
        RuleActionType: names("block", "redirect", "allow", "upgradeScheme", "modifyHeaders", "allowAllRequests"),
        ResourceType: names(...requestKinds),
        RequestMethod: names("connect", "delete", "get", "head", "options", "patch", "post", "put", "other"),
        HeaderOperation: names("append", "set", "remove"),
        DomainType: names("firstParty", "thirdParty"),
        UnsupportedRegexReason: names("syntaxError", "memoryLimitExceeded"),
        MAX_NUMBER_OF_DYNAMIC_AND_SESSION_RULES: 5000,
        MAX_NUMBER_OF_DISABLED_STATIC_RULES: 5000,
    });
}
if (waiting_namespaces.webNavigation !== undefined) {
    ObjectAssign(waiting_namespaces.webNavigation, {
        TransitionType: names("link", "typed", "auto_bookmark", "auto_subframe", "manual_subframe", "generated", "start_page", "form_submit",
            "reload", "keyword", "keyword_generated"),
        TransitionQualifier: names("client_redirect", "server_redirect", "forward_back", "from_address_bar"),
    });
}
if (waiting_namespaces.contextMenus !== undefined) {
    ObjectAssign(waiting_namespaces.contextMenus, {
        ContextType: names("all", "page", "frame", "selection", "link", "editable", "image", "video", "audio", "launcher", "browser_action",
            "page_action", "action"),
        ItemType: names("normal", "checkbox", "radio", "separator"),
    });
}
if (waiting_namespaces.notifications !== undefined) {
    ObjectAssign(waiting_namespaces.notifications, {
        TemplateType: names("basic", "image", "list", "progress"),
        PermissionLevel: names("granted", "denied"),
        getPermissionLevel: method(function () { return "granted"; }),
        onPermissionLevelChanged: makeEvent().event,
        onShowSettings: makeEvent().event,
    });
}
if (waiting_namespaces.cookies !== undefined) {
    ObjectAssign(waiting_namespaces.cookies, {
        SameSiteStatus: names("no_restriction", "lax", "strict", "unspecified"),
        OnChangedCause: names("evicted", "expired", "explicit", "expired_overwrite", "overwrite"),
    });
}
if (waiting_namespaces.idle !== undefined)
    waiting_namespaces.idle.IdleState = names("active", "idle", "locked");

// --- management --------------------------------------------------------------------
// What an extension may ask about itself is there for every one; the
// others, and turning them on and off, for one that asks for "management".
const management = {
    getSelf: method(function () { return ask("management.getSelf"); }),
    uninstallSelf: method(function (options) {
        return ask("management.uninstallSelf", { options: options === null || options === undefined ? {} : options }).then(function () {});
    }),
    getPermissionWarningByManifest: method(function () { return []; }),
    ExtensionType: names("extension", "hosted_app", "packaged_app", "legacy_packaged_app", "theme", "login_screen_extension"),
    ExtensionInstallType: names("admin", "development", "normal", "sideload", "other"),
    ExtensionDisabledReason: names("unknown", "permissions_increase"),
    LaunchType: names("OPEN_AS_REGULAR_TAB", "OPEN_AS_PINNED_TAB", "OPEN_AS_WINDOW", "OPEN_FULL_SCREEN"),
};
if (asksFor("management")) {
    ObjectAssign(management, silentEvents(["onInstalled", "onUninstalled", "onEnabled", "onDisabled"]), {
        getAll: method(function () { return ask("management.getAll"); }),
        get: method(function (wanted) { return ask("management.get", { id: String(wanted) }); }),
        getPermissionWarningById: method(function () { return []; }),
        setEnabled: method(function (wanted, enabled) {
            return ask("management.setEnabled", { id: String(wanted), enabled: enabled === true }).then(function () {});
        }),
        uninstall: unsupported("management.uninstall"),
    });
}

// --- privacy -----------------------------------------------------------------------
// The browser's settings an extension may read and change. Each is what it
// is here: the things these settings turn off are things this browser does
// not do (no address is guessed ahead and fetched, a link's ping attribute
// is never sent, nothing is suggested from a service, no password is kept),
// so a setting says so, and an extension that turns one off finds it off.
if (asksFor("privacy")) {
    const setting = function (value, fixed) {
        let now = value;
        let own = false;
        const changed = makeEvent();
        return {
            get: method(function () {
                return { value: now, levelOfControl: fixed ? "not_controllable" : own ? "controlled_by_this_extension" : "controllable_by_this_extension" };
            }),
            set: method(function (details) {
                const wanted = details !== null && typeof details === "object" ? details.value : undefined;
                if (fixed && wanted !== value)
                    return Promise_.reject(new Error_("This browser has no such setting to change."));
                if (!fixed && wanted !== now) {
                    now = wanted;
                    changed.fire({ value: now, levelOfControl: "controlled_by_this_extension" });
                }
                own = !fixed;
                return undefined;
            }),
            clear: method(function () {
                own = false;
                if (now !== value) {
                    now = value;
                    changed.fire({ value: now, levelOfControl: "controllable_by_this_extension" });
                }
            }),
            onChange: changed.event,
        };
    };
    waiting_namespaces.privacy = {
        network: {
            networkPredictionEnabled: setting(false, true),
            // (No page can open a peer connection here, so every policy
            // for them holds.)
            webRTCIPHandlingPolicy: setting("disable_non_proxied_udp", false),
            peerConnectionEnabled: setting(false, true),
            httpsOnlyMode: setting("never", true),
            globalPrivacyControl: setting(false, true),
        },
        services: {
            alternateErrorPagesEnabled: setting(false, true),
            autofillEnabled: setting(false, true),
            autofillAddressEnabled: setting(false, true),
            autofillCreditCardEnabled: setting(false, true),
            passwordSavingEnabled: setting(false, true),
            safeBrowsingEnabled: setting(false, true),
            safeBrowsingExtendedReportingEnabled: setting(false, true),
            searchSuggestEnabled: setting(false, true),
            spellingServiceEnabled: setting(false, true),
            translationServiceEnabled: setting(false, true),
        },
        websites: {
            hyperlinkAuditingEnabled: setting(false, true),
            referrersEnabled: setting(true, true),
            doNotTrackEnabled: setting(false, true),
            protectedContentEnabled: setting(false, true),
            topicsEnabled: setting(false, true),
            fledgeEnabled: setting(false, true),
            adMeasurementEnabled: setting(false, true),
            relatedWebsiteSetsEnabled: setting(false, true),
            thirdPartyCookiesAllowed: setting(true, true),
            firstPartyIsolate: setting(false, true),
            resistFingerprinting: setting(false, true),
        },
        IPHandlingPolicy: names("default", "default_public_and_private_interfaces", "default_public_interface_only", "disable_non_proxied_udp"),
    };
}

// --- downloads ---------------------------------------------------------------------
// The browser's own downloads (ui/DownloadManager.h): begun, found, paused
// and told of as they change.
if (asksFor("downloads")) {
    const byId = function (name) {
        return method(function (wanted) { return ask("downloads." + name, { id: wanted }).then(function () {}); });
    };
    const byQuery = function (name) {
        return method(function (query) { return ask("downloads." + name, { query: query === null || query === undefined ? {} : query }); });
    };
    waiting_namespaces.downloads = {
        download: method(function (options) { return ask("downloads.download", { options: options === undefined ? null : options }); }),
        search: byQuery("search"),
        erase: byQuery("erase"),
        pause: byId("pause"),
        resume: byId("resume"),
        cancel: byId("cancel"),
        removeFile: unsupported("downloads.removeFile"),
        open: unsupported("downloads.open"),
        show: unsupported("downloads.show"),
        showDefaultFolder: unsupported("downloads.showDefaultFolder"),
        getFileIcon: unsupported("downloads.getFileIcon"),
        acceptDanger: method(function () {}),
        setShelfEnabled() {},
        setUiOptions: method(function () {}),
        onCreated: namedEvent("downloads.onCreated"),
        onChanged: namedEvent("downloads.onChanged"),
        onErased: namedEvent("downloads.onErased"),
        onDeterminingFilename: makeEvent().event,
        State: names("in_progress", "interrupted", "complete"),
        DangerType: names("file", "url", "content", "uncommon", "host", "unwanted", "safe", "accepted", "allowlistedByPolicy", "asyncScanning",
            "asyncLocalPasswordScanning", "passwordProtected", "blockedTooLarge", "sensitiveContentWarning", "sensitiveContentBlock",
            "deepScannedFailed", "deepScannedSafe", "deepScannedOpenedDangerous", "promptForScanning", "promptForLocalPasswordScanning",
            "accountCompromise", "blockedScanFailed", "forceSaveToGdrive"),
        FilenameConflictAction: names("uniquify", "overwrite", "prompt"),
        InterruptReason: names("FILE_FAILED", "FILE_ACCESS_DENIED", "FILE_NO_SPACE", "FILE_NAME_TOO_LONG", "FILE_TOO_LARGE", "FILE_VIRUS_INFECTED",
            "FILE_TRANSIENT_ERROR", "FILE_BLOCKED", "FILE_SECURITY_CHECK_FAILED", "FILE_TOO_SHORT", "FILE_HASH_MISMATCH", "FILE_SAME_AS_SOURCE",
            "NETWORK_FAILED", "NETWORK_TIMEOUT", "NETWORK_DISCONNECTED", "NETWORK_SERVER_DOWN", "NETWORK_INVALID_REQUEST", "SERVER_FAILED",
            "SERVER_NO_RANGE", "SERVER_BAD_CONTENT", "SERVER_UNAUTHORIZED", "SERVER_CERT_PROBLEM", "SERVER_FORBIDDEN", "SERVER_UNREACHABLE",
            "SERVER_CONTENT_LENGTH_MISMATCH", "SERVER_CROSS_ORIGIN_REDIRECT", "USER_CANCELED", "USER_SHUTDOWN", "CRASH"),
    };
}

// --- offscreen ---------------------------------------------------------------------
// One document of the extension's own, shown nowhere, for what its service
// worker cannot do itself (parse a document, play a sound, keep a clipboard).
// It and the rest of the extension talk by messages.
if (asksFor("offscreen")) {
    waiting_namespaces.offscreen = {
        createDocument: method(function (parameters) {
            return ask("offscreen.createDocument", { parameters: parameters === undefined ? null : parameters }).then(function () {});
        }),
        closeDocument: method(function () { return ask("offscreen.closeDocument").then(function () {}); }),
        hasDocument: method(function () { return ask("offscreen.hasDocument"); }),
        Reason: names("TESTING", "AUDIO_PLAYBACK", "IFRAME_SCRIPTING", "DOM_SCRAPING", "BLOBS", "DOM_PARSER", "USER_MEDIA", "DISPLAY_MEDIA",
            "WEB_RTC", "CLIPBOARD", "LOCAL_STORAGE", "WORKERS", "BATTERY_STATUS", "MATCH_MEDIA", "GEOLOCATION"),
    };
}

// --- sidePanel, sidebarAction ------------------------------------------------------
// The extension's own page beside the page in front: Chrome's side panel,
// asked for by permission, and Firefox's sidebar, there for an extension
// whose manifest names one. They are one panel under two sets of names.
function sideCall(name)
{
    return method(function (details) {
        return ask("sidePanel." + name, { details: details === null || details === undefined ? {} : details });
    });
}
if (asksFor("sidePanel")) {
    waiting_namespaces.sidePanel = {
        setOptions: sideCall("setOptions"),
        getOptions: sideCall("getOptions"),
        setPanelBehavior: sideCall("setPanelBehavior"),
        getPanelBehavior: sideCall("getPanelBehavior"),
        open: sideCall("open"),
        close: sideCall("close"),
        getLayout: sideCall("getLayout"),
        onOpened: namedEvent("sidePanel.onOpened"),
        onClosed: namedEvent("sidePanel.onClosed"),
        Side: names("left", "right"),
    };
}
if (manifest().sidebar_action) {
    // (Said to be the sidebar's: what is refused is refused in Firefox's words.)
    const sidebarCall = function (name) {
        return method(function () { return ask("sidePanel." + name, { details: {}, sidebar: true }); });
    };
    waiting_namespaces.sidebarAction = {
        open: sidebarCall("open"),
        close: sideCall("close"),
        toggle: sidebarCall("toggle"),
        isOpen: sideCall("isOpen"),
        setPanel: method(function (details) {
            const given = details === null || details === undefined ? {} : details;
            return ask("sidePanel.setOptions", { details: { path: given.panel === null ? undefined : given.panel, tabId: given.tabId } });
        }),
        getPanel: sideCall("getPanel"),
        setTitle: sideCall("setTitle"),
        getTitle: sideCall("getTitle"),
        setIcon: sideCall("setIcon"),
    };
}

// --- proxy --------------------------------------------------------------------------
// The proxy requests go through, for an extension that asked to decide it
// (the shell keeps what it sets, with the extension, and puts it in force):
// Chrome's settings object, and Firefox's of the same name with its own
// shape of value. A proxy that asks to be signed in to is answered through
// webRequest.onAuthRequired.
if (asksFor("proxy")) {
    const given = function (details) { return details === undefined || details === null ? {} : details; };
    const proxy = {
        settings: {
            get: method(function (details) { return ask("proxy.settings.get", { details: given(details) }); }),
            set: method(function (details) { return ask("proxy.settings.set", { details: given(details) }); }),
            clear: method(function (details) { return ask("proxy.settings.clear", { details: given(details) }); }),
            onChange: namedEvent("proxy.settings.onChange"),
        },
    };
    if (gecko) {
        // Not raised yet: a proxy chosen request by request (onRequest),
        // and what went wrong with one (onError).
        ObjectAssign(proxy, silentEvents(["onRequest", "onError"]));
    } else {
        // Not raised yet: what went wrong with a proxy.
        ObjectAssign(proxy, silentEvents(["onProxyError"]), {
            Mode: names("direct", "auto_detect", "pac_script", "fixed_servers", "system"),
            Scheme: names("http", "https", "quic", "socks4", "socks5"),
        });
    }
    waiting_namespaces.proxy = proxy;
}

// --- browsingData -------------------------------------------------------------------
// What the browser has kept, cleared as the reader's own "clear browsing
// data" clears it (the shell's): since a moment, of the kinds named.
if (asksFor("browsingData")) {
    const given = function (options) { return options === undefined || options === null ? {} : options; };
    const one = function (kind) {
        return method(function (options) {
            return ask("browsingData.remove", { options: given(options), kinds: { [kind]: true } }).then(function () {});
        });
    };
    waiting_namespaces.browsingData = {
        settings: method(function () { return ask("browsingData.settings"); }),
        remove: method(function (options, kinds) {
            return ask("browsingData.remove", { options: given(options), kinds: given(kinds) }).then(function () {});
        }),
        removeCache: one("cache"),
        removeCookies: one("cookies"),
        removeDownloads: one("downloads"),
        removeFormData: one("formData"),
        removeHistory: one("history"),
        removeLocalStorage: one("localStorage"),
        removePasswords: one("passwords"),
        removePluginData: one("pluginData"),
    };
    if (!gecko) {
        ObjectAssign(waiting_namespaces.browsingData, {
            removeAppcache: one("appcache"),
            removeCacheStorage: one("cacheStorage"),
            removeFileSystems: one("fileSystems"),
            removeIndexedDB: one("indexedDB"),
            removeServiceWorkers: one("serviceWorkers"),
            removeWebSQL: one("webSQL"),
        });
    }
}

// --- contextualIdentities ---------------------------------------------------------
if (gecko && asksFor("contextualIdentities")) {
    // Firefox's containers: the reader's own, made, renamed, recolored and
    // taken away here as in the settings (the shell keeps them). One is
    // named by its cookie store, "firefox-container-<number>".
    const given = function (details) { return details === undefined || details === null ? {} : details; };
    waiting_namespaces.contextualIdentities = {
        query: method(function (details) { return ask("contextualIdentities.query", { details: given(details) }); }),
        get: method(function (store) { return ask("contextualIdentities.get", { id: String(store) }); }),
        create: method(function (details) { return ask("contextualIdentities.create", { details: given(details) }); }),
        update: method(function (store, details) { return ask("contextualIdentities.update", { id: String(store), details: given(details) }); }),
        remove: method(function (store) { return ask("contextualIdentities.remove", { id: String(store) }); }),
        move: method(function (stores, position) {
            return ask("contextualIdentities.move", { ids: ArrayIsArray(stores) ? stores : [stores], position }).then(function () {});
        }),
        onCreated: namedEvent("contextualIdentities.onCreated"),
        onUpdated: namedEvent("contextualIdentities.onUpdated"),
        onRemoved: namedEvent("contextualIdentities.onRemoved"),
    };
}

// --- identity -----------------------------------------------------------------------
// Signing in to a service for the extension: the page of the service is
// opened by the shell, which watches it for the address the service sends
// the reader back to — an address of the extension's own that is no site.
// Chrome's own account (getAuthToken and the rest) is not here: there is
// no account the browser is signed in to, which is what those then say.
if (asksFor("identity")) {
    const identity = {
        getRedirectURL: function (path) {
            const rest = path === undefined || path === null ? "" : String(path);
            return bridge.redirect + (rest.charAt(0) === "/" ? rest.slice(1) : rest);
        },
        launchWebAuthFlow: method(function (details) {
            return ask("identity.launchWebAuthFlow", { details: details === null || details === undefined ? {} : details });
        }),
    };
    if (!gecko) {
        ObjectAssign(identity, silentEvents(["onSignInChanged"]), {
            getAuthToken: method(function () { return Promise_.reject(new Error_("The user is not signed in.")); }),
            getProfileUserInfo: method(function () { return { email: "", id: "" }; }),
            removeCachedAuthToken: method(function () {}),
            clearAllCachedAuthTokens: method(function () {}),
            getAccounts: method(function () { return []; }),
            AccountStatus: names("SYNC", "ANY"),
        });
    }
    waiting_namespaces.identity = identity;
}

// --- userScripts, contentScripts ---------------------------------------------------
// Scripts whose source the extension holds, registered to run in pages
// (ext/Scripts.h). Chrome keeps this API off until the reader turns on a
// switch for the extension; here an extension the reader installed that
// asks for it has it.
if (asksFor("userScripts") && manifest().manifest_version === 3) {
    const filtered = function (name) {
        return method(function (filter) { return ask("userScripts." + name, { filter: filter === undefined ? null : filter }); });
    };
    const listed = function (name) {
        return method(function (scripts) { return ask("userScripts." + name, { scripts }).then(function () {}); });
    };
    waiting_namespaces.userScripts = {
        register: listed("register"),
        update: listed("update"),
        unregister: method(function (filter) {
            return ask("userScripts.unregister", { filter: filter === undefined ? null : filter }).then(function () {});
        }),
        getScripts: filtered("getScripts"),
        configureWorld: method(function (properties) {
            return ask("userScripts.configureWorld", { properties: properties === undefined ? null : properties }).then(function () {});
        }),
        getWorldConfigurations: method(function () { return ask("userScripts.getWorldConfigurations"); }),
        resetWorldConfiguration: method(function (worldId) {
            return ask("userScripts.resetWorldConfiguration", { worldId: worldId === undefined ? null : worldId }).then(function () {});
        }),
        execute: unsupported("userScripts.execute"),
        ExecutionWorld: names("MAIN", "USER_SCRIPT"),
    };
    runtime.onUserScriptMessage = onUserScriptMessage.event;
    runtime.onUserScriptConnect = onUserScriptConnect.event;
}
// Firefox's older way to the same end: one script a call, which lasts
// until what the call answered with is told to unregister it.
if (gecko && manifest().manifest_version === 2) {
    waiting_namespaces.contentScripts = {
        register: method(function (options) {
            return ask("contentScripts.register", { options: options === undefined ? null : options }).then(function (made) {
                return {
                    unregister: method(function () { return ask("contentScripts.unregister", { id: made.id }).then(function () {}); }),
                };
            });
        }),
    };
}

// --- declarativeContent ------------------------------------------------------------
// Rules that show an extension's button on the pages they describe. The
// button is shown on every page here, so a rule has nothing left to do:
// the rules are kept and can be read back.
if (asksFor("declarativeContent")) {
    const rules = [];
    let made = 0;
    const kind = function (name) {
        return function (given) {
            ObjectAssign(this, given !== null && typeof given === "object" ? given : {});
            this.instanceType = "declarativeContent." + name;
        };
    };
    waiting_namespaces.declarativeContent = {
        PageStateMatcher: kind("PageStateMatcher"),
        ShowAction: kind("ShowAction"),
        ShowPageAction: kind("ShowPageAction"),
        SetIcon: kind("SetIcon"),
        RequestContentScript: kind("RequestContentScript"),
        PageStateMatcherInstanceType: names("declarativeContent.PageStateMatcher"),
        ShowActionInstanceType: names("declarativeContent.ShowAction"),
        ShowPageActionInstanceType: names("declarativeContent.ShowPageAction"),
        SetIconInstanceType: names("declarativeContent.SetIcon"),
        RequestContentScriptInstanceType: names("declarativeContent.RequestContentScript"),
        onPageChanged: {
            addRules: method(function (added) {
                for (const rule of ArrayIsArray(added) ? added : []) {
                    const kept = ObjectAssign({}, rule);
                    if (typeof kept.id !== "string")
                        kept.id = "_" + (++made);
                    if (typeof kept.priority !== "number")
                        kept.priority = 100;
                    rules.push(kept);
                }
                return rules.slice(rules.length - (ArrayIsArray(added) ? added.length : 0));
            }),
            removeRules: method(function (ids) {
                for (let at = rules.length - 1; at >= 0; --at) {
                    if (!ArrayIsArray(ids) || ids.indexOf(rules[at].id) >= 0)
                        rules.splice(at, 1);
                }
            }),
            getRules: method(function (ids) {
                return rules.filter(function (rule) { return !ArrayIsArray(ids) || ids.indexOf(rule.id) >= 0; });
            }),
        },
    };
}

function watched(target, path, told)
{
    const kept = new Map_();
    const where = bridge.content ? "content script" : bridge.background ? "background" : "page";
    return new Proxy_(target, {
        get(of, key, receiver) {
            if (typeof key !== "string")
                return ReflectGet(of, key, receiver);
            if (!(key in of)) {
                if (key !== "then" && key !== "toJSON" && !told.has(path + "." + key)) {
                    told.add(path + "." + key);
                    bridge.note("missing " + path + "." + key + " (" + where + " of " + id + ")");
                }
                return undefined;
            }
            const value = ReflectGet(of, key, receiver);
            // The parts with names of their own beneath them are watched
            // too; an event and a function are as they were.
            if (value === null || typeof value !== "object" || typeof value.addListener === "function" || ArrayIsArray(value)
                || ObjectIsFrozen(value))
                return value;
            if (!kept.has(key))
                kept.set(key, watched(value, path + "." + key, told));
            return kept.get(key);
        },
    });
}

// A script in a page of the web has the part of the API both stores give
// one: messages to its extension, its storage and its words.
// A user script has the messages between it and its extension, and no more.
const userRuntime = { id, sendMessage: runtime.sendMessage, connect: runtime.connect, onMessage: runtime.onMessage, onConnect: runtime.onConnect };
ObjectDefineProperty(userRuntime, "lastError", ObjectGetOwnPropertyDescriptor(runtime, "lastError"));
// An element's shadow tree, open or closed: an extension's own scripts may
// look inside what a page's scripts may not. Chrome has it as a function,
// and Firefox as a property of every element in a content script's world.
const dom = { openOrClosedShadowRoot(element) { return bridge.shadowRoot(element); } };
if (gecko && bridge.content && !bridge.userScript && global.Element !== undefined) {
    ObjectDefineProperty(global.Element.prototype, "openOrClosedShadowRoot", {
        get() { return bridge.shadowRoot(this); },
        enumerable: false,
        configurable: true,
    });
}
const api = bridge.userScript
    ? { runtime: userRuntime }
    : bridge.content
    ? { runtime, i18n, storage, dom, extension: { getURL: urlOf, inIncognitoContext: bridge.privateTab } }
    : { runtime, i18n, storage, permissions, extension, tabs, windows, action, browserAction: action, pageAction, scripting, alarms, management, dom };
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
    // A worker has no storage of the page's kind, and scripts written for
    // one put their own in its place: the names are theirs to give.
    define("localStorage", undefined);
    define("sessionStorage", undefined);
    // What a script asks to find out that it is in a service worker.
    define("ServiceWorkerGlobalScope", global.constructor);
    define("WorkerGlobalScope", global.constructor);
    global.addEventListener("load", function () {
        for (const name of ["install", "activate"]) {
            const event = new Event_(name);
            event.waitUntil = function () {};
            global.dispatchEvent(event);
        }
    }, { once: true });
}

// For whoever is finding out what an extension needs (SASHFOLD_EXT_TRACE):
// the API seen through a watcher that tells of each name read and not
// there, once, with the kind of script that read it.
const shown = bridge.trace > 0 ? watched(api, "chrome", new Set_()) : api;
ObjectDefineProperty(global, "chrome", { value: shown, writable: true, enumerable: false, configurable: true });
ObjectDefineProperty(global, "browser", { value: shown, writable: true, enumerable: false, configurable: true });
})
