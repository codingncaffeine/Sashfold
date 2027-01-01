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
const String_ = String;
const TypeError_ = TypeError;
const ObjectKeys = Object.keys;
const ObjectGetPrototypeOf = Object.getPrototypeOf;
const ObjectFreeze = Object.freeze;
const ObjectDefineProperty = Object.defineProperty;
const ObjectGetOwnPropertyDescriptor = Object.getOwnPropertyDescriptor;
const ObjectAssign = Object.assign;
const ArrayIsArray = Array.isArray;
const Map_ = Map;
const Set_ = Set;
const WeakSet_ = WeakSet;
const Proxy_ = Proxy;
const ReflectGet = Reflect.get;
const ObjectIsFrozen = Object.isFrozen;
const setTimeout_ = global.setTimeout;
const clearTimeout_ = global.clearTimeout;
const DateNow = Date.now;
const queueMicrotask_ = global.queueMicrotask;
const console_ = global.console;
const URL_ = global.URL;
const Event_ = global.Event;
const MessageEvent_ = global.MessageEvent;
const Request_ = global.Request;
const atob_ = global.atob;
const Uint8Array_ = Uint8Array;
const ArrayBuffer_ = ArrayBuffer;
const EventTarget_ = global.EventTarget;
const bytesFromBase64 = Uint8Array.fromBase64;
const ReflectApply = Reflect.apply;
const bytesToBase64 = Uint8Array.prototype.toBase64;

const id = bridge.id;
const base = bridge.base;
// Written for Firefox, and not for Chrome: where the two differ.
const gecko = base.indexOf("moz-extension:") === 0;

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
    const all = function () { return listeners.slice(); };
    return { event, fire, count, all };
}

// --- Calls -------------------------------------------------------------------------
let lastError;
let lastErrorRead = false;

// One call to the host: its result parsed, or an Error of its words.
function ask(method, args, crossed)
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
            waiting.set(answer.pending, { resolve, reject, crossed });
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
const requestExtras = {
    onBeforeRequest: ["blocking", "requestBody"],
    onBeforeSendHeaders: ["requestHeaders", "blocking"],
    onSendHeaders: ["requestHeaders"],
    onHeadersReceived: ["blocking", "responseHeaders"],
    onAuthRequired: ["responseHeaders", "blocking", "asyncBlocking"],
    onResponseStarted: ["responseHeaders"],
    onBeforeRedirect: ["responseHeaders"],
    onCompleted: ["responseHeaders"],
    onErrorOccurred: [],
};
// What a listener is added with, held to what the event takes: the words
// for what is wrong with it, or nothing.
function requestMisuse(name, filter, extra)
{
    const listOf = function (value, one, names) {
        if (!ArrayIsArray(value))
            return "Invalid type: expected array, found " + typeof value + ".";
        for (let i = 0; i < value.length; ++i) {
            if (typeof value[i] !== "string")
                return "Error at index " + i + ": Invalid type: expected string, found " + typeof value[i] + ".";
            if (names !== undefined && names.indexOf(value[i]) < 0)
                return "Error at index " + i + ": Value must be one of " + names.join(", ") + ".";
        }
        return undefined;
    };
    if (filter === null || typeof filter !== "object" || ArrayIsArray(filter))
        return "Error at parameter 'filter': Invalid type: expected webRequest.RequestFilter, found " + (filter === null ? "null" : typeof filter) + ".";
    const known = gecko ? ["urls", "types", "tabId", "windowId", "incognito"] : ["urls", "types", "tabId", "windowId"];
    for (const key of ObjectKeys(filter)) {
        const value = filter[key];
        if (known.indexOf(key) < 0)
            return "Error at parameter 'filter': Unexpected property: '" + key + "'.";
        if (value === undefined || value === null)
            continue;
        const wrong = key === "urls" ? listOf(value)
            : key === "types" ? listOf(value, "types", gecko ? geckoRequestKinds : requestKinds)
            : key === "incognito" ? (typeof value === "boolean" ? undefined : "Invalid type: expected boolean, found " + typeof value + ".")
            : typeof value === "number" ? undefined : "Invalid type: expected integer, found " + typeof value + ".";
        if (wrong !== undefined)
            return "Error at parameter 'filter': Error at property '" + key + "': " + wrong;
    }
    if (filter.urls === undefined || filter.urls === null)
        return "Error at parameter 'filter': Missing required property 'urls'.";
    if (extra === undefined || extra === null)
        return undefined;
    const wrong = listOf(extra, "extraInfoSpec", gecko ? requestExtras[name] : requestExtras[name].concat("extraHeaders"));
    if (wrong !== undefined)
        return "Error at parameter 'extraInfoSpec': " + wrong;
    if (extra.indexOf("blocking") >= 0 && extra.indexOf("asyncBlocking") >= 0)
        return "Error at parameter 'extraInfoSpec': 'blocking' and 'asyncBlocking' cannot be used together.";
    return undefined;
}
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
            // (Chrome takes one function for several filters; Firefox once.)
            if (gecko && placeOf(callback) >= 0)
                return;
            const wrong = requestMisuse(name, filter, extra);
            if (wrong !== undefined)
                throw new TypeError_((gecko ? "" : "Error in invocation of webRequest." + name + ".addListener: ") + wrong);
            const number = ++requestListenersMade;
            const answer = JSONParse(bridge.call("webRequest.listen", JSONStringify({
                event: name,
                listener: number,
                filter: filter !== null && typeof filter === "object" ? filter : {},
                extra: ArrayIsArray(extra) ? extra : [],
            })));
            // What the host will not have, Chrome finds out later and says
            // on the console: the listener is there, and hears nothing.
            if (typeof answer.error === "string") {
                if (gecko)
                    throw new Error_(answer.error);
                console_.error("Unchecked runtime.lastError: " + answer.error);
            }
            // (Added as "asyncBlocking", a listener answers by calling
            // what it is handed after the details, in its own time.)
            listeners.push({ callback, number, later: ArrayIsArray(extra) && extra.indexOf("asyncBlocking") >= 0 });
        },
        removeListener(callback) {
            for (let at = placeOf(callback); at >= 0; at = placeOf(callback)) {
                tell("webRequest.unlisten", { event: name, listener: listeners[at].number });
                listeners.splice(at, 1);
            }
        },
        hasListener(callback) { return placeOf(callback) >= 0; },
        hasListeners() { return listeners.length > 0; },
    };
}

function deliverRequest(event)
{
    const listeners = requestListeners.get(event.event);
    // (Bytes come in base64, and are handed over as bytes.)
    const sent = event.details.requestBody;
    if (sent !== undefined && ArrayIsArray(sent.raw)) {
        for (const part of sent.raw) {
            const text = atob_(part.bytes);
            const bytes = new Uint8Array_(text.length);
            for (let i = 0; i < text.length; ++i)
                bytes[i] = text.charCodeAt(i);
            part.bytes = bytes.buffer;
        }
    }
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

// A filter put on a request's response (webRequest.filterResponseData, which
// only Firefox has): its body comes here a piece at a time, and what is
// written is what the page gets. The host (ext/Requests.h) sends the next
// piece once this one is said to be taken, so that one held back — the
// filter is suspended — holds back the rest.
const filters = new Map_();
const filterKey = {};
let filterHears;
const StreamFilter = gecko && class StreamFilter extends EventTarget_ {
    #number;
    #status = "uninitialized";
    #error = "";
    #taken = 0;
    #held = undefined; // a piece that came while suspended
    #owed = false; // a piece was handled while suspended, and is not said to be
    #handlers = { __proto__: null };
    static { filterHears = function (filter, event) { filter.#hear(event); }; }

    constructor(key, number)
    {
        if (key !== filterKey)
            throw new TypeError_("Illegal constructor.");
        super();
        this.#number = number;
    }
    get status() { return this.#status; }
    get error() { return this.#error; }
    write(data)
    {
        const bytes = data instanceof ArrayBuffer_ ? new Uint8Array_(data) : data;
        if (!(bytes instanceof Uint8Array_))
            throw new TypeError_("StreamFilter.write: Argument 1 could not be converted to any of: ArrayBuffer, Uint8Array.");
        this.#only("write", "transferringdata", "suspended", "finishedtransferringdata");
        this.#say("write", { data: ReflectApply(bytesToBase64, bytes, []) });
    }
    suspend()
    {
        this.#only("suspend", "transferringdata", "suspended");
        this.#status = "suspended";
    }
    resume()
    {
        this.#only("resume", "transferringdata", "suspended");
        this.#status = "transferringdata";
        if (this.#owed) {
            this.#owed = false;
            this.#say("took", { taken: this.#taken });
        }
        const held = this.#held;
        this.#held = undefined;
        if (held !== undefined)
            this.#hand(held);
    }
    disconnect()
    {
        if (this.#status === "disconnected")
            return;
        this.#only("disconnect", "transferringdata", "suspended", "finishedtransferringdata");
        this.#end("disconnected", "disconnect");
    }
    close()
    {
        if (this.#status === "closed")
            return;
        this.#only("close", "transferringdata", "suspended", "finishedtransferringdata");
        this.#end("closed", "close");
    }
    get onstart() { return this.#handler("start"); }
    set onstart(handler) { this.#handle("start", handler); }
    get ondata() { return this.#handler("data"); }
    set ondata(handler) { this.#handle("data", handler); }
    get onstop() { return this.#handler("stop"); }
    set onstop(handler) { this.#handle("stop", handler); }
    get onerror() { return this.#handler("error"); }
    set onerror(handler) { this.#handle("error", handler); }

    #handler(type)
    {
        const handler = this.#handlers[type];
        return handler === undefined ? null : handler;
    }
    // (Set again, it keeps its place among the listeners.)
    #handle(type, handler)
    {
        const first = !(type in this.#handlers);
        this.#handlers[type] = typeof handler === "function" ? handler : null;
        if (first) {
            this.addEventListener(type, (event) => {
                const current = this.#handlers[type];
                if (current !== null)
                    ReflectApply(current, this, [event]);
            });
        }
    }
    #only(what, ...statuses)
    {
        if (statuses.indexOf(this.#status) < 0)
            throw new Error_("StreamFilter." + what + ": the filter is " + this.#status + ".");
    }
    #say(what, more) { tell("webRequest.filter", ObjectAssign({ filter: this.#number, what }, more)); }
    #end(status, word)
    {
        this.#status = status;
        this.#held = undefined;
        filters.delete(this.#number);
        this.#say(word, { taken: this.#taken });
    }
    #fire(type, data)
    {
        const event = new Event_(type);
        if (data !== undefined)
            ObjectDefineProperty(event, "data", { value: data, enumerable: true, configurable: true });
        this.dispatchEvent(event);
    }
    #hand(data)
    {
        ++this.#taken;
        this.#fire("data", bytesFromBase64(data).buffer);
        if (this.#status === "suspended")
            this.#owed = true;
        else if (this.#status === "transferringdata")
            this.#say("took", { taken: this.#taken });
    }
    #hear(event)
    {
        switch (event.what) {
        case "start":
            this.#status = "transferringdata";
            this.#fire("start");
            return;
        case "data":
            if (this.#status === "suspended")
                this.#held = event.data;
            else if (this.#status === "transferringdata")
                this.#hand(event.data);
            return;
        case "stop":
            if (this.#status !== "suspended" && this.#status !== "transferringdata")
                return;
            this.#status = "finishedtransferringdata";
            this.#fire("stop");
            return;
        case "error":
            this.#status = "failed";
            this.#error = event.error;
            filters.delete(this.#number);
            this.#fire("error");
            return;
        }
    }
};
function filterResponse(requestId)
{
    if (arguments.length < 1 || typeof requestId !== "string")
        throw new Error_("Incorrect argument types for webRequest.filterResponseData.");
    const answer = JSONParse(bridge.call("webRequest.filter", JSONStringify({ what: "create", request: +requestId || 0 })));
    const number = typeof answer.result === "number" ? answer.result : 0;
    const filter = new StreamFilter(filterKey, number);
    if (number > 0)
        filters.set(number, filter);
    else
        setTimeout_(function () { filterHears(filter, { what: "error", error: "Invalid request ID" }); }, 0);
    return filter;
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

// An event of webNavigation, whose listeners may each name the addresses
// they are to hear of: { url: [filter, ...] }, any one of which will do.
// Every part a filter names has to fit.
const addressTests = {
    hostContains: function (url, text) { return ("." + url.hostname).includes(text); },
    hostEquals: function (url, text) { return url.hostname === text; },
    hostPrefix: function (url, text) { return url.hostname.startsWith(text); },
    hostSuffix: function (url, text) { return url.hostname.endsWith(text); },
    pathContains: function (url, text) { return url.pathname.includes(text); },
    pathEquals: function (url, text) { return url.pathname === text; },
    pathPrefix: function (url, text) { return url.pathname.startsWith(text); },
    pathSuffix: function (url, text) { return url.pathname.endsWith(text); },
    queryContains: function (url, text) { return url.search.slice(1).includes(text); },
    queryEquals: function (url, text) { return url.search.slice(1) === text; },
    queryPrefix: function (url, text) { return url.search.slice(1).startsWith(text); },
    querySuffix: function (url, text) { return url.search.slice(1).endsWith(text); },
    urlContains: function (url, text) { return url.plain.includes(text); },
    urlEquals: function (url, text) { return url.plain === text; },
    urlPrefix: function (url, text) { return url.plain.startsWith(text); },
    urlSuffix: function (url, text) { return url.plain.endsWith(text); },
    urlMatches: function (url, text) { return new RegExp(text).test(url.plain); },
    originAndPathMatches: function (url, text) { return new RegExp(text).test(url.plain.split("?")[0]); },
    schemes: function (url, list) { return list.includes(url.protocol.slice(0, -1)); },
    ports: function (url, list) {
        const usual = { "http:": 80, "https:": 443, "ftp:": 21 };
        const port = url.port === "" ? usual[url.protocol] : Number(url.port);
        return list.some(function (one) { return typeof one === "number" ? one === port : port >= one[0] && port <= one[1]; });
    },
};
function addressFits(filters, address)
{
    let url;
    try {
        url = new URL(address);
    } catch (error) {
        return false;
    }
    const parts = { hostname: url.hostname, pathname: url.pathname, search: url.search, protocol: url.protocol, port: url.port,
        plain: url.href.split("#")[0] };
    return filters.some(function (filter) {
        return ObjectKeys(filter).every(function (part) {
            const test = addressTests[part];
            return filter[part] === undefined || filter[part] === null || (test !== undefined && test(parts, filter[part]));
        });
    });
}
function navigationEvent(name)
{
    const made = makeEvent();
    const wanted = new Map();
    const event = ObjectAssign({}, made.event, {
        addListener(listener, filter) {
            if (filter !== undefined && filter !== null && filter.url !== undefined) {
                if (!ArrayIsArray(filter.url) || filter.url.length === 0)
                    throw new Error_(gecko ? "filter.url array expected" : "filters.url should be an array of UrlFilter");
                for (const part of filter.url.flatMap(function (one) { return ObjectKeys(one); })) {
                    if (addressTests[part] === undefined)
                        throw new Error_("Unexpected property: '" + part + "'.");
                }
                wanted.set(listener, filter.url);
            } else {
                wanted.delete(listener);
            }
            made.event.addListener(listener);
        },
        removeListener(listener) {
            wanted.delete(listener);
            made.event.removeListener(listener);
        },
    });
    const fire = function (details) {
        for (const listener of made.all()) {
            const filters = wanted.get(listener);
            if (filters !== undefined && !addressFits(filters, details.url))
                continue;
            try {
                listener(details);
            } catch (error) {
                console_.error(error);
            }
        }
        return [];
    };
    named.set(name, { event, fire, count: made.count, all: made.all });
    return event;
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
    if (!loaded && event.type !== "reply" && event.type !== "storage" && event.type !== "webRequest" && event.type !== "filter") {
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
        else if (event.unanswered === true)
            asked.resolve(unanswered);
        else
            asked.resolve(asked.crossed === true && event.result !== undefined ? opened(event.result) : event.result);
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
            port.message.fire(port.native ? event.message : opened(event.message), port.face);
        return;
    }
    case "port.disconnect": {
        const port = ports.get(event.port);
        if (port === undefined)
            return;
        ports.delete(event.port);
        port.open = false;
        if (typeof event.error === "string" && gecko) {
            port.face.error = new Error_(event.error);
        } else if (typeof event.error === "string") {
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
    case "webRequest":
        deliverRequest(event);
        return;
    case "fetch":
        deliverFetch(event);
        return;
    case "filter": {
        const filter = filters.get(event.filter);
        if (filter !== undefined)
            filterHears(filter, event);
        return;
    }
    case "event": {
        const raised = named.get(event.name);
        if (bridge.trace > 0 && (raised === undefined || raised.count() === 0))
            bridge.note("has no listener for " + event.name, true);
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
        // (Called with nothing at all where there is nothing to say.)
        if (value === undefined)
            callback();
        else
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

// A call whose arguments are not what the method takes: Chrome throws it
// at whoever called, callback or none.
const misuses = new WeakSet_();
function misuse(call, at, words)
{
    const error = new TypeError_("Error in invocation of " + call + ": " + at + words);
    misuses.add(error);
    return error;
}

// Chrome looks a call's arguments over before anything is done, and throws
// at what does not fit. `shape` names what an object may hold: "any",
// "boolean", or "integer", with the least it may be after it; and with a "!"
// before that, what it has to hold.
function fits(call, parameter, value, shape)
{
    if (gecko || value === null || typeof value !== "object")
        return;
    const at = "Error at parameter '" + parameter + "': ";
    for (const key of ObjectKeys(value)) {
        if (!(key in shape))
            throw misuse(call, at, "Unexpected property: '" + key + "'.");
        const [kind, least] = shape[key].replace("!", "").split(" ");
        const given = value[key];
        if (kind === "any" || given === null || given === undefined)
            continue;
        const problem = "Error at property '" + key + "': ";
        if (kind === "boolean" ? typeof given !== "boolean" : typeof given !== "number" || given !== (given | 0))
            throw misuse(call, at + problem, "Invalid type: expected " + kind + ", found " + (ArrayIsArray(given) ? "array" : typeof given) + ".");
        if (least !== undefined && given < +least)
            throw misuse(call, at + problem, "Value must be at least " + least + ".");
    }
    for (const key of ObjectKeys(shape)) {
        if (shape[key].startsWith("!") && (value[key] === undefined || value[key] === null))
            throw misuse(call, at, "Missing required property '" + key + "'.");
    }
}
const tabUpdate = { __proto__: null, url: "any", active: "boolean", highlighted: "boolean", selected: "boolean", pinned: "boolean", muted: "boolean",
    openerTabId: "integer 0", autoDiscardable: "boolean" };
const tabMove = { __proto__: null, windowId: "integer -2", index: "!integer -1" };
const windowCreate = { __proto__: null, url: "any", tabId: "integer 0", left: "integer", top: "integer", width: "integer 0", height: "integer 0", focused: "boolean",
    incognito: "boolean", type: "any", state: "any", setSelfAsOpener: "boolean" };

function method(make)
{
    return function (...args) {
        const callback = args.length > 0 && typeof args[args.length - 1] === "function" ? args.pop() : undefined;
        let promise;
        try {
            promise = Promise_.resolve(make(...args));
        } catch (error) {
            // (A call that fails is a rejection in Firefox, whenever it does.)
            if (!gecko && (callback === undefined || (error !== null && typeof error === "object" && misuses.has(error))))
                throw error;
            promise = Promise_.reject(error);
        }
        if (callback === undefined)
            return promise;
        callBack(promise, callback);
        return undefined;
    };
}

// The same for a method whose refusals come from the browser and not from
// the shape of its arguments: those are the promise's in Chrome too.
function askingMethod(make)
{
    return method(function (...args) {
        try {
            return make(...args);
        } catch (error) {
            if (error instanceof TypeError_)
                throw error;
            return Promise_.reject(error);
        }
    });
}

// The same for a method that sends a message, which may be heard and not
// answered: that is an error to a callback of Chrome's, and nothing to a
// promise or to Firefox.
function messageMethod(make)
{
    return function (...args) {
        const callback = args.length > 0 && typeof args[args.length - 1] === "function" ? args.pop() : undefined;
        const strict = callback !== undefined && !gecko;
        return method(function () {
            return make(...args).then(function (answer) {
                if (answer !== unanswered)
                    return answer;
                if (strict)
                    throw new Error_("The message port closed before a response was received.");
                return undefined;
            });
        })(...(callback === undefined ? [] : [callback]));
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
    if (list.length > 9 && !gecko)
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
    if (manifestText === undefined) {
        const read = localized(JSONParse(bridge.manifest));
        // (Firefox's older name for the key answers as well.)
        const settings = read.browser_specific_settings;
        if (gecko && settings !== null && typeof settings === "object" && settings.gecko)
            read.applications = settings;
        manifestText = JSONStringify(read);
    }
    // A copy for every asker: one page's changes are not another's.
    return JSONParse(manifestText);
}

function urlOf(path)
{
    if (typeof path !== "string")
        throw new TypeError_("runtime.getURL: the path must be a string");
    return base + (path.charAt(0) === "/" ? path.slice(1) : path);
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
// And apart again what another extension sends.
const onMessageExternal = makeEvent();
const onConnectExternal = makeEvent();
function heardBy(event, own, users, others)
{
    if (event.external === true)
        return others;
    if (event.sender !== null && typeof event.sender === "object" && event.sender.userScript === true) {
        delete event.sender.userScript;
        return users;
    }
    return own;
}

// What JSON says of a value; what it cannot say (a function, undefined) is
// left out of it.
function packed(value)
{
    const text = JSONStringify(value);
    return text === undefined ? "null" : text;
}

// A message, an answer to one, on its way to another part of the extension
// and come from there. In Chrome it crosses as JSON; in Firefox it is a
// structured clone, which keeps a Map, a Date, a typed array and undefined
// what they are, and refuses a function. `unanswered` is a message's answer
// when it was heard and nobody answers.
const unanswered = {};
// (What a content script holds of the page's objects is a copy of them by the
// time it is cloned: see pageAccess.)
let settled = function (value) { return value; };
const largestMessage = 64 * 1024 * 1024;
function crossing(value)
{
    if (gecko)
        return JSONStringify(bridge.clone(settled(value)));
    let text;
    try {
        text = value === undefined ? "null" : JSONStringify(value);
    } catch (error) {
        text = undefined;
    }
    if (text === undefined)
        throw new Error_("Could not serialize message.");
    if (text.length > largestMessage)
        throw new Error_("Message exceeded maximum allowed size of 64MiB.");
    return text;
}
function opened(message)
{
    return gecko && typeof message === "string" ? bridge.unclone(message) : message;
}

// What a listener that failed says to who sent the message.
function wordsOf(error)
{
    if (error !== null && typeof error === "object" && typeof error.message === "string")
        return error.message;
    return gecko ? "An unexpected error occurred" : "A runtime.onMessage listener's promise rejected without an Error";
}

// A message from another part of the extension, or from another extension:
// every listener hears it, and the first to answer — by sendResponse, now
// or (having returned true) later, or by a promise it returns — answers the
// sender, with what its promise is rejected with where it is.
function deliverMessage(event)
{
    const request = event.request;
    const onMessage = heardBy(event, messageHeard, onUserScriptMessage, onMessageExternal);
    if (onMessage.count() === 0) {
        tell("runtime.decline", { request, how: 0 });
        return;
    }
    let answered = false;
    const failWith = function (error) {
        if (answered)
            return;
        answered = true;
        tell("runtime.respond", { request, error: wordsOf(error) });
    };
    const sendResponse = function (response) {
        if (answered)
            return;
        let answer;
        try {
            answer = crossing(response);
        } catch (error) {
            // (An answer that cannot cross is the one who gives it to hear of.)
            if (gecko)
                failWith(error);
            throw error;
        }
        answered = true;
        tell("runtime.respond", response === undefined && !gecko ? { request } : { request, response: answer });
    };
    const message = opened(event.message);
    let later = false;
    for (const listener of onMessage.all()) {
        let value;
        try {
            value = listener(message, event.sender, sendResponse);
        } catch (error) {
            console_.error(error);
            if (gecko)
                failWith(error);
            continue;
        }
        if (value === true) {
            later = true;
        } else if (value !== null && typeof value === "object" && typeof value.then === "function") {
            later = true;
            value.then(sendResponse).then(undefined, failWith);
        }
    }
    if (!answered)
        tell("runtime.decline", { request, how: later ? 2 : 1 });
}

// One end of a port: postMessage, disconnect and its two events.
function makePort(number, name, sender, native)
{
    const message = makeEvent();
    const disconnected = makeEvent();
    const port = { open: true, message, disconnected, face: undefined, native: native === true };
    const face = {
        name,
        postMessage(value) {
            if (!port.open)
                throw new Error_(gecko ? "Attempt to postMessage on disconnected port" : "Attempting to use a disconnected port object");
            tell("port.post", { port: number, message: port.native ? packed(value) : crossing(value) });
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
    if (gecko)
        face.error = null;
    port.face = face;
    ports.set(number, port);
    return face;
}

function deliverConnect(event)
{
    const onConnect = heardBy(event, connectHeard, onUserScriptConnect, onConnectExternal);
    if (onConnect.count() === 0) {
        tell("port.decline", { port: event.port });
        return;
    }
    const face = makePort(event.port, event.name, event.sender);
    tell("port.accept", { port: event.port });
    onConnect.fire(face);
}

// The extension a call is for: this one, unless another is named.
function target(named)
{
    if (named === undefined || named === null || named === "")
        return id;
    if (typeof named !== "string")
        throw new Error_("runtime.sendMessage's extensionId argument is invalid");
    if (!gecko && !/^[a-p]{32}$/.test(named))
        throw new Error_("Invalid extension id: '" + named + "'");
    if (bridge.userScript && named !== id)
        throw new Error_("User scripts may not message external extensions.");
    return named;
}

// connect(), connect(info), connect(extensionId) and connect(extensionId, info).
function connect(...args)
{
    const named = typeof args[0] === "string" || args[0] === null || args[0] === undefined ? args.shift() : undefined;
    const info = args[0] !== null && typeof args[0] === "object" ? args[0] : {};
    const name = typeof info.name === "string" ? info.name : "";
    const answer = JSONParse(bridge.call("runtime.connect", JSONStringify({ name, extension: target(named) })));
    if (typeof answer.error === "string")
        throw new Error_(answer.error);
    return makePort(answer.result.port, name);
}

// sendMessage(message), (message, options), (extensionId, message) and
// (extensionId, message, options): two are the last but one where the first
// could be an extension and the second is no options. An empty object is
// options to Firefox and a message to Chrome.
function sendMessage(...args)
{
    if (args.length === 0) {
        throw gecko ? new Error_("runtime.sendMessage's message argument is missing")
                    : new TypeError_("Error in invocation of runtime.sendMessage(optional string extensionId, any message, optional object options, optional function callback): No matching signature.");
    }
    const none = function (value) {
        return value === null || value === undefined || (typeof value === "object" && ObjectKeys(value).length === 0);
    };
    let named;
    let message = args[0];
    let options;
    if (args.length === 2) {
        if (gecko ? !none(args[1]) : typeof args[0] === "string" || args[0] === null || args[0] === undefined)
            [named, message] = args;
        else
            options = args[1];
    } else if (args.length > 2) {
        [named, message, options] = args;
    }
    if (gecko && !none(options))
        throw new Error_("runtime.sendMessage's options argument is invalid");
    if (gecko && args.length > 3)
        throw new Error_("runtime.sendMessage received too many arguments");
    return ask("runtime.sendMessage", { message: crossing(message), extension: target(named) }, true);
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
    sendMessage: messageMethod(sendMessage),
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
            const port = makePort(number, String(name), undefined, true);
            const reason = answer.error;
            queueMicrotask_(function () { act({ type: "port.disconnect", port: number, error: reason }); });
            return port;
        }
        return makePort(answer.result.port, String(name), undefined, true);
    },
    sendNativeMessage: method(function (name, message) {
        return ask("runtime.sendNativeMessage", { name: String(name), message: packed(message) });
    }),
    onMessage: onMessage.event,
    onMessageExternal: onMessageExternal.event,
    onConnect: onConnect.event,
    onConnectExternal: onConnectExternal.event,
    onInstalled: namedEvent("runtime.onInstalled"),
    onStartup: namedEvent("runtime.onStartup"),
    onSuspend: namedEvent("runtime.onSuspend"),
    onSuspendCanceled: namedEvent("runtime.onSuspendCanceled"),
    onUpdateAvailable: namedEvent("runtime.onUpdateAvailable"),
};
// (Never raised: no extension is found slow here.)
if (gecko)
    runtime.onPerformanceWarning = makeEvent().event;
ObjectDefineProperty(runtime, "lastError", {
    get() {
        lastErrorRead = true;
        return gecko && lastError === undefined ? null : lastError;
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
// What a value is kept as: its JSON. Firefox keeps structured clones in its
// local and session areas, so there what JSON would lose — a Date, a Map, a
// Blob, undefined inside an object — is kept as a clone, which begins with
// a '#' as no JSON does.
function sameThroughJSON(value)
{
    if (value === null || typeof value === "string" || typeof value === "boolean")
        return true;
    if (typeof value === "number")
        return value - value === 0 && !(value === 0 && 1 / value < 0);
    if (typeof value !== "object")
        return false;
    const prototype = ObjectGetPrototypeOf(value);
    if (ArrayIsArray(value) ? ObjectKeys(value).length !== value.length : prototype !== null && ObjectGetPrototypeOf(prototype) !== null)
        return false;
    return ObjectKeys(value).every(function (key) { return key !== "toJSON" && sameThroughJSON(value[key]); });
}
function keptAs(area, given)
{
    const value = settled(given);
    if (!gecko)
        return JSONStringify(value);
    if (area === "sync") {
        let text;
        try {
            text = JSONStringify(value === undefined ? null : value);
        } catch (error) {
            throw new Error_("cyclic object value");
        }
        if (text === undefined)
            throw new Error_("DataCloneError: The object could not be cloned.");
        return text;
    }
    if (value === undefined)
        return undefined;
    let cloned;
    try {
        cloned = bridge.clone(value);
    } catch (error) {
        throw new Error_("DataCloneError: The object could not be cloned.");
    }
    return sameThroughJSON(value) ? JSONStringify(value) : "#" + cloned;
}
function keptValue(text)
{
    return text[0] === "#" ? bridge.unclone(text.slice(1)) : JSONParse(text);
}

function deliverStorage(event)
{
    // (What is kept for the session is no concern of Firefox's content scripts.)
    if (gecko && bridge.content && event.area === "session")
        return;
    const changes = {};
    for (const key of ObjectKeys(event.changes)) {
        const change = {};
        const was = event.changes[key].old;
        const is = event.changes[key].new;
        if (was !== null)
            change.oldValue = keptValue(was);
        if (is !== null)
            change.newValue = keptValue(is);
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
                    // As a stored value would have come back.
                    for (const key of ObjectKeys(defaults)) {
                        const text = defaults[key] === undefined ? undefined : keptAs(area, defaults[key]);
                        if (text !== undefined)
                            out[key] = keptValue(text);
                    }
                }
                for (const key of ObjectKeys(found))
                    out[key] = keptValue(found[key]);
                return out;
            });
        }),
        set: method(function (items) {
            if (items === null || typeof items !== "object" || ArrayIsArray(items))
                throw new TypeError_("storage." + area + ".set: the items must be an object");
            const list = [];
            // (Firefox refuses what cannot be kept, with nothing stored.)
            for (const key of ObjectKeys(items)) {
                const text = keptAs(area, items[key]);
                if (text === undefined)
                    continue; // a function, or undefined: nothing to store
                list.push([key, text]);
            }
            return ask("storage.set", { area, items: list }).then(function () {}, function (error) {
                throw gecko && String(error && error.message).endsWith(" quota exceeded")
                    ? new Error_("QuotaExceededError: storage." + area + " API call exceeded its quota limitations.") : error;
            });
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
        setAccessLevel: method(function (options) {
            const level = options !== null && typeof options === "object" ? options.accessLevel : undefined;
            if (level !== "TRUSTED_CONTEXTS" && level !== "TRUSTED_AND_UNTRUSTED_CONTEXTS")
                throw new TypeError_("storage." + area + ".setAccessLevel: accessLevel must be TRUSTED_CONTEXTS or TRUSTED_AND_UNTRUSTED_CONTEXTS");
            return ask("storage.access", { area, level }).then(function () {});
        }),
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
    get: method(function () {
        if (gecko)
            throw new Error_("Managed storage manifest not found");
        return {};
    }),
    getBytesInUse: method(function () { return 0; }),
    set: method(function () { throw new Error_("storage.managed is read-only."); }),
    remove: method(function () { throw new Error_("storage.managed is read-only."); }),
    clear: method(function () { throw new Error_("storage.managed is read-only."); }),
    onChanged: makeEvent().event,
};
const storage = { local, sync, session, managed, onChanged: storageChanged.event };
if (gecko && bridge.content)
    delete storage.session;

// --- permissions, extension --------------------------------------------------------
// What the extension has now: its manifest's, and what the reader let it
// have since. The store knows both; asking for more is the shell's, which
// puts the question to the reader.
function wantedAccess(given)
{
    const from = given !== null && typeof given === "object" ? given : {};
    return { permissions: ArrayIsArray(from.permissions) ? from.permissions : [], origins: ArrayIsArray(from.origins) ? from.origins : [] };
}

const permissions = {
    getAll: method(function () { return ask("permissions.getAll"); }),
    contains: method(function (wanted) { return ask("permissions.contains", wantedAccess(wanted)); }),
    request: method(function (wanted) { return ask("permissions.request", wantedAccess(wanted)); }),
    remove: method(function (given) { return ask("permissions.remove", wantedAccess(given)); }),
    onAdded: namedEvent("permissions.onAdded"),
    onRemoved: namedEvent("permissions.onRemoved"),
};

const extension = {
    getURL: urlOf,
    inIncognitoContext: bridge.privateTab,
    // (Each page of an extension's has a thread and a heap of its own: the
    // windows of the others are not to be had. What a page asks here is
    // mostly which of them it is itself.)
    getBackgroundPage() { return bridge.background && !bridge.serviceWorker ? global.window : null; },
    getViews(wanted) {
        const by = wanted !== null && typeof wanted === "object" ? wanted : {};
        const fitting = (typeof by.type !== "string" || by.type === bridge.view) && (typeof by.tabId !== "number" || by.tabId === bridge.tab);
        return fitting && !bridge.serviceWorker ? [global.window] : [];
    },
    isAllowedIncognitoAccess: method(function () { return bridge.privateAllowed; }),
    isAllowedFileSchemeAccess: method(function () { return false; }),
};

if (!gecko && manifest().manifest_version === 2) {
    extension.sendMessage = extension.sendRequest = runtime.sendMessage;
    extension.connect = connect;
    extension.onMessage = extension.onRequest = runtime.onMessage;
    extension.onMessageExternal = extension.onRequestExternal = runtime.onMessageExternal;
    extension.onConnect = runtime.onConnect;
    extension.onConnectExternal = runtime.onConnectExternal;
    ObjectDefineProperty(extension, "lastError", ObjectGetOwnPropertyDescriptor(runtime, "lastError"));
}

// --- tabs, windows -----------------------------------------------------------------
// The shell's to answer: each goes to it and comes back as a reply.
function orUndefined(value)
{
    return value === null ? undefined : value;
}

// The one frame, or document, a message to a tab is for; -1 and empty: all.
function frameNamed(options)
{
    return options !== null && typeof options === "object" && typeof options.frameId === "number" ? options.frameId : -1;
}
function documentNamed(options)
{
    return options !== null && typeof options === "object" && typeof options.documentId === "string" ? options.documentId : "";
}

// (tabId, properties) with the tab left out: (undefined, properties).
function tabAndProperties(first, second)
{
    if (first !== null && typeof first === "object")
        return { tab: undefined, props: first };
    return { tab: first === null ? undefined : first, props: second === null || second === undefined ? {} : second };
}

const tabs = {
    query: method(function (info) {
        if (!gecko && info === undefined)
            throw misuse("tabs.query(object queryInfo, optional function callback)", "", "No matching signature.");
        return ask("tabs.query", { query: info === null || info === undefined ? {} : info });
    }),
    get: method(function (tabId) { return ask("tabs.get", { tab: tabId }); }),
    getCurrent: method(function () { return ask("tabs.getCurrent").then(orUndefined); }),
    create: method(function (props) { return ask("tabs.create", { props: props === null || props === undefined ? {} : props }); }),
    update: method(function (first, second) {
        const args = tabAndProperties(first, second);
        fits("tabs.update(optional integer tabId, object updateProperties, optional function callback)", "updateProperties", args.props, tabUpdate);
        return ask("tabs.update", args);
    }),
    reload: method(function (first, second) { return ask("tabs.reload", tabAndProperties(first, second)).then(function () {}); }),
    remove: method(function (ids) { return ask("tabs.remove", { tabs: ArrayIsArray(ids) ? ids : [ids] }).then(function () {}); }),
    // One tab named by itself is answered by itself, in Chrome.
    move: method(function (ids, props) {
        const single = !ArrayIsArray(ids);
        fits("tabs.move([integer|array] tabIds, object moveProperties, optional function callback)", "moveProperties", props, tabMove);
        return ask("tabs.move", { tabs: single ? [ids] : ids, props: props === null || props === undefined ? {} : props })
            .then(function (moved) { return single && !gecko ? moved[0] : moved; });
    }),
    highlight: method(function (info) { return ask("tabs.highlight", { props: info === null || info === undefined ? {} : info }); }),
    goBack: method(function (tabId) { return ask("tabs.goBack", { tab: orUndefined(tabId) }).then(function () {}); }),
    goForward: method(function (tabId) { return ask("tabs.goForward", { tab: orUndefined(tabId) }).then(function () {}); }),
    getZoom: method(function (tabId) { return ask("tabs.getZoom", { tab: orUndefined(tabId) }); }),
    // (tabId, factor) with the tab left out: (factor).
    setZoom: method(function (first, second) {
        const alone = second === undefined;
        return ask("tabs.setZoom", { tab: alone ? undefined : orUndefined(first), factor: alone ? first : second }).then(function () {});
    }),
    getZoomSettings: method(function (tabId) { return ask("tabs.getZoomSettings", { tab: orUndefined(tabId) }); }),
    setZoomSettings: method(function (first, second) { return ask("tabs.setZoomSettings", tabAndProperties(first, second)).then(function () {}); }),
    duplicate: method(function (tabId) { return ask("tabs.duplicate", { tab: tabId }); }),
    // To the extension's scripts in that tab's page.
    sendMessage: messageMethod(function (tabId, message, options) {
        return ask("tabs.sendMessage", { tab: tabId, frame: frameNamed(options), document: documentNamed(options), message: crossing(message) }, true);
    }),
    connect(tabId, info) {
        const name = info !== null && typeof info === "object" && typeof info.name === "string" ? info.name : "";
        const answer = JSONParse(bridge.call("tabs.connect", JSONStringify({ tab: tabId, frame: frameNamed(info), document: documentNamed(info), name })));
        if (typeof answer.error === "string")
            throw new Error_(answer.error);
        return makePort(answer.result.port, name);
    },
    onCreated: namedEvent("tabs.onCreated"),
    onUpdated: namedEvent("tabs.onUpdated"),
    onRemoved: namedEvent("tabs.onRemoved"),
    onActivated: namedEvent("tabs.onActivated"),
    onHighlighted: namedEvent("tabs.onHighlighted"),
    onMoved: namedEvent("tabs.onMoved"),
    onReplaced: makeEvent().event,
    onAttached: namedEvent("tabs.onAttached"),
    onDetached: namedEvent("tabs.onDetached"),
    onZoomChange: namedEvent("tabs.onZoomChange"),
    TAB_ID_NONE: -1,
    MutedInfoReason: { USER: "user", CAPTURE: "capture", EXTENSION: "extension" },
    TabStatus: gecko ? { LOADING: "loading", COMPLETE: "complete" } : { UNLOADED: "unloaded", LOADING: "loading", COMPLETE: "complete" },
    WindowType: { NORMAL: "normal", POPUP: "popup", PANEL: "panel", APP: "app", DEVTOOLS: "devtools" },
    ZoomSettingsMode: { AUTOMATIC: "automatic", MANUAL: "manual", DISABLED: "disabled" },
    ZoomSettingsScope: { PER_ORIGIN: "per-origin", PER_TAB: "per-tab" },
};
if (!gecko) {
    tabs.TAB_INDEX_NONE = -1;
    tabs.SPLIT_VIEW_ID_NONE = -1;
    tabs.MAX_CAPTURE_VISIBLE_TAB_CALLS_PER_SECOND = 2;
}
if (!gecko && manifest().manifest_version === 2) {
    // What Chrome keeps for the extensions written before tabs.query, and
    // the names its events had.
    tabs.getSelected = method(function (windowId) {
        return tabs.query({ active: true, windowId: windowId === null || windowId === undefined ? -2 : windowId }).then(function (found) { return found[0]; });
    });
    tabs.getAllInWindow = method(function (windowId) {
        return tabs.query({ windowId: windowId === null || windowId === undefined ? -2 : windowId });
    });
    const selected = makeEvent();
    const activeChanged = makeEvent();
    const highlightChanged = makeEvent();
    tabs.onActivated.addListener(function (info) {
        selected.fire(info.tabId, { windowId: info.windowId });
        activeChanged.fire(info.tabId, { windowId: info.windowId });
    });
    tabs.onHighlighted.addListener(function (info) { highlightChanged.fire(info); });
    tabs.onSelectionChanged = selected.event;
    tabs.onActiveChanged = activeChanged.event;
    tabs.onHighlightChanged = highlightChanged.event;
}

const windows = {
    get: method(function (windowId, info) { return ask("windows.get", { window: windowId, info: info === undefined ? null : info }); }),
    getCurrent: method(function (info) { return ask("windows.get", { window: -2, info: info === undefined ? null : info }); }),
    getLastFocused: method(function (info) { return ask("windows.getLastFocused", { info: info === undefined ? null : info }); }),
    getAll: method(function (info) { return ask("windows.getAll", { info: info === undefined ? null : info }); }),
    create: method(function (props) {
        fits("windows.create(optional object createData, optional function callback)", "createData", props, windowCreate);
        return ask("windows.create", { props: props === null || props === undefined ? {} : props });
    }),
    update: method(function (windowId, props) { return ask("windows.update", { window: windowId, props: props === null || props === undefined ? {} : props }); }),
    remove: method(function (windowId) { return ask("windows.remove", { window: windowId }).then(function () {}); }),
    onCreated: namedEvent("windows.onCreated"),
    onRemoved: namedEvent("windows.onRemoved"),
    onFocusChanged: namedEvent("windows.onFocusChanged"),
    onBoundsChanged: makeEvent().event,
    WINDOW_ID_NONE: -1,
    WINDOW_ID_CURRENT: -2,
    CreateType: gecko ? { NORMAL: "normal", POPUP: "popup", PANEL: "panel", DETACHED_PANEL: "detached_panel" } : { NORMAL: "normal", POPUP: "popup", PANEL: "panel" },
    WindowState: { NORMAL: "normal", MINIMIZED: "minimized", MAXIMIZED: "maximized", FULLSCREEN: "fullscreen", LOCKED_FULLSCREEN: "locked-fullscreen" },
    WindowType: { NORMAL: "normal", POPUP: "popup", PANEL: "panel", APP: "app", DEVTOOLS: "devtools" },
};

// --- scripting, and the tabs methods that came before it ---------------------------
// What is sent goes to the host as a list of sources, each a text or a
// file of the package, with the documents it is for; the page they are in
// answers (BrowserExtensions.cpp, run_injection). A function is sent as its text,
// called with its arguments.
function given(value)
{
    return value !== undefined && value !== null;
}

function inject(asked)
{
    return ask("scripting.execute", asked);
}

// The documents a call of scripting's names.
function injectionTarget(details)
{
    if (details === null || typeof details !== "object" || details.target === null || typeof details.target !== "object")
        throw new TypeError_("scripting: the details name no target");
    const target = details.target;
    const frames = given(target.frameIds);
    const documents = given(target.documentIds);
    if (gecko) {
        if (documents && frames)
            throw new Error_("Cannot specify both 'documentIds' and 'frameIds'.");
        if (target.allFrames && frames)
            throw new Error_("Cannot specify both 'allFrames' and 'frameIds'.");
        if (target.allFrames && documents)
            throw new Error_("Cannot specify both 'allFrames' and 'documentIds'.");
    } else if (target.allFrames && (frames || documents)) {
        throw new Error_("Cannot specify 'allFrames' if either 'frameIds' or 'documentIds' is specified.");
    } else if (documents && frames) {
        throw new Error_("Cannot specify both 'frameIds' and 'documentIds'.");
    }
    return { api: "scripting", tab: target.tabId, frames: target.frameIds, documents: target.documentIds, allFrames: target.allFrames === true };
}

function fileSources(files)
{
    if (files.length === 0 && !gecko)
        throw new Error_("At least one file must be specified.");
    return files.map(function (file) { return { file: String_(file) }; });
}

// (A null inside an object does not cross in Chrome.)
function argumentsText(args)
{
    if (!given(args))
        return "";
    return args.map(function (one, index) {
        let text;
        try {
            text = JSONStringify(one, gecko ? undefined : function (key, value) {
                return value === null && key !== "" && !ArrayIsArray(this) ? undefined : value;
            });
        } catch (error) {
            text = undefined;
        }
        if (text === undefined && gecko)
            return "null";
        if (text === undefined) {
            throw misuse("scripting.executeScript(scripting.ScriptInjection injection, optional function callback)",
                "Error at parameter 'injection': Error at property 'args': Error at index " + index + ": ", "Value is unserializable.");
        }
        return text;
    }).join(",");
}

// What each document's scripts came to.
function injectionResults(results)
{
    if (gecko) {
        for (const one of results) {
            if (typeof one.error === "string")
                one.error = new Error_(one.error);
            else
                one.result = opened(one.result);
        }
    }
    return results;
}

function injectSheets(details, kind)
{
    const asked = injectionTarget(details);
    if (given(details.files) === given(details.css))
        throw new Error_(gecko ? "Exactly one of files and css must be specified." : "Exactly one of 'css' and 'files' must be specified.");
    asked.kind = kind;
    asked.sources = given(details.files) ? fileSources(details.files) : [{ code: String_(details.css) }];
    asked.user = details.origin === "USER";
    return inject(asked).then(function () {});
}

// tabs.executeScript, insertCSS and removeCSS: one text or one file, for
// one frame or for it and all below it.
function tabsInjection(name, kind, first, second)
{
    const { tab, props } = tabAndProperties(first, second);
    const wrong = function (key, words) {
        return misuse("tabs." + name + "(optional integer tabId, extensionTypes.InjectDetails details, optional function callback)",
            "Error at parameter 'details': Error at property '" + key + "': ", words);
    };
    if (!gecko && typeof props.frameId === "number" && props.frameId < 0)
        throw wrong("frameId", "Value must be at least 0.");
    if (given(props.cssOrigin) && props.cssOrigin !== "author" && props.cssOrigin !== "user")
        throw wrong("cssOrigin", "Value must be one of author, user.");
    const code = given(props.code);
    const file = given(props.file);
    if (gecko) {
        if (code === file)
            throw new Error_(name + " requires either a 'code' or a 'file' property, but not both");
        if (given(props.frameId) && props.allFrames)
            throw new Error_("'frameId' and 'allFrames' are mutually exclusive");
    } else if (!code && (!file || props.file === "")) {
        throw new Error_("No source code or file specified.");
    } else if (code && file) {
        throw new Error_("Code and file should not be specified at the same time in the second argument.");
    } else if (kind === "script" && given(props.cssOrigin)) {
        throw new Error_("CSS origin should be specified only for CSS code.");
    }
    return inject({
        api: "tabs", kind, tab, sources: [code ? { code: String_(props.code) } : { file: String_(props.file) }],
        frames: given(props.frameId) ? [props.frameId] : undefined, allFrames: props.allFrames === true,
        matchAboutBlank: props.matchAboutBlank === true, atStart: props.runAt === "document_start", user: props.cssOrigin === "user",
    });
}

const scripting = {
    executeScript: askingMethod(function (details) {
        const asked = injectionTarget(details);
        const files = given(details.files);
        if (!gecko && given(details.func) && given(details.function))
            throw new Error_("Both 'func' and 'function' were specified. Only 'func' should be used.");
        const called = given(details.func) || gecko ? details.func : details.function;
        if (files === given(called)) {
            throw new Error_(gecko ? "Exactly one of files and func must be specified."
                                   : "Exactly one of 'func' and 'files' must be specified");
        }
        if (files && given(details.args))
            throw new Error_("'args' may not be used with file injections.");
        asked.kind = "script";
        asked.sources = files ? fileSources(details.files) : [{ code: "(" + String_(called) + ")(" + argumentsText(details.args) + ")" }];
        asked.world = details.world === "MAIN" ? "MAIN" : "ISOLATED";
        asked.atStart = details.injectImmediately === true;
        return inject(asked).then(injectionResults);
    }),
    insertCSS: askingMethod(function (details) { return injectSheets(details, "insert"); }),
    removeCSS: askingMethod(function (details) { return injectSheets(details, "remove"); }),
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
tabs.executeScript = askingMethod(function (first, second) {
    return tabsInjection("executeScript", "script", first, second).then(function (results) { return gecko ? results.map(opened) : results; });
});
tabs.insertCSS = askingMethod(function (first, second) { return tabsInjection("insertCSS", "insert", first, second).then(function () {}); });
tabs.removeCSS = askingMethod(function (first, second) { return tabsInjection("removeCSS", "remove", first, second).then(function () {}); });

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
    create: method(function (first, second) {
        const unnamed = (first === null || first === undefined) && second !== undefined;
        const name = typeof first === "string" ? first : "";
        const info = typeof first === "string" || unnamed ? second : first;
        if (info === null || typeof info !== "object")
            throw new TypeError_("alarms.create: the alarm has no time");
        dropAlarm(name);
        if (!gecko && alarmsSet.size >= 500)
            throw new Error_("An extension cannot have more than 500 active alarms.");
        const alarm = { name, at: DateNow(), period: typeof info.periodInMinutes === "number" ? info.periodInMinutes : undefined, timer: undefined };
        if (typeof info.when === "number")
            alarm.at = info.when;
        else if (typeof info.delayInMinutes === "number")
            alarm.at += info.delayInMinutes * 60000;
        else if (alarm.period !== undefined)
            alarm.at += alarm.period * 60000;
        alarmsSet.set(name, alarm);
        armAlarm(alarm);
    }),
    get: method(function (name) {
        const alarm = alarmsSet.get(typeof name === "string" ? name : "");
        return alarm === undefined ? undefined : alarmAsTold(alarm);
    }),
    getAll: method(function () { return Array.from(alarmsSet.values(), alarmAsTold); }),
    clear: method(function (name) { return dropAlarm(typeof name === "string" ? name : ""); }),
    // (Firefox says nothing of whether there were any.)
    clearAll: method(function () {
        const any = alarmsSet.size > 0;
        for (const name of Array.from(alarmsSet.keys()))
            dropAlarm(name);
        return gecko ? undefined : any;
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
if (asksFor("alarms"))
    waiting_namespaces.alarms = alarms;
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
    // Raised when what a listener answered gives way to another's answer.
    if (!gecko)
        requests.onActionIgnored = namedEvent("webRequest.onActionIgnored");
    if (gecko && asksFor("webRequestBlocking")) {
        requests.filterResponseData = filterResponse;
        ObjectDefineProperty(global, "StreamFilter", { value: StreamFilter, writable: true, configurable: true });
    }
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
    waiting_namespaces.webNavigation = ObjectAssign(silentEvents(["onTabReplaced"]), {
        onBeforeNavigate: navigationEvent("webNavigation.onBeforeNavigate"),
        onCreatedNavigationTarget: navigationEvent("webNavigation.onCreatedNavigationTarget"),
        onCommitted: navigationEvent("webNavigation.onCommitted"),
        onDOMContentLoaded: navigationEvent("webNavigation.onDOMContentLoaded"),
        onCompleted: navigationEvent("webNavigation.onCompleted"),
        onErrorOccurred: navigationEvent("webNavigation.onErrorOccurred"),
        onHistoryStateUpdated: navigationEvent("webNavigation.onHistoryStateUpdated"),
        onReferenceFragmentUpdated: navigationEvent("webNavigation.onReferenceFragmentUpdated"),
        getFrame: method(function (details) {
            const asked = details !== null && typeof details === "object" ? details : {};
            const byDocument = typeof asked.documentId === "string";
            if (!byDocument && (typeof asked.tabId !== "number" || typeof asked.frameId !== "number"))
                throw new Error_("Either documentId or both tabId and frameId must be specified.");
            if (byDocument && !/^[0-9A-F]{32}$/.test(asked.documentId)) {
                if (gecko)
                    return Promise_.resolve(null);
                throw new Error_("Invalid documentId.");
            }
            return ask("webNavigation.getFrame", { tab: asked.tabId, frame: asked.frameId, document: asked.documentId });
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
    const background = manifest().background;
    const comesAndGoes = background !== undefined && background !== null && (background.service_worker !== undefined || background.persistent === false);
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
            const then = typeof callback === "function" ? callback : function () {};
            // A background that comes and goes has no function to call later,
            // and makes its entries anew each time: by their names.
            const wrong = gecko || !comesAndGoes ? undefined
                : given.id === undefined ? "Extensions using event pages or Service Workers must pass an id parameter to chrome.contextMenus.create"
                : given.onclick !== undefined && given.onclick !== null
                    ? "Extensions using event pages or Service Workers cannot pass an onclick parameter to chrome.contextMenus.create. "
                        + "Instead, use the chrome.contextMenus.onClicked event."
                    : undefined;
            if (wrong !== undefined) {
                callBack(Promise_.reject(new Error_(wrong)), then);
                return name;
            }
            if (typeof given.onclick === "function")
                handlers.set(name, given.onclick);
            const done = ask("contextMenus.create", { properties: ObjectAssign(sent(given), { id: name }) }).then(function () {});
            callBack(done, then);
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
    waiting_namespaces.cookies = {
        onChanged: namedEvent("cookies.onChanged"),
        OnChangedCause: names("evicted", "expired", "explicit", "expired_overwrite", "overwrite"),
        get: cookieCall("get"),
        getAll: cookieCall("getAll"),
        set: cookieCall("set"),
        remove: cookieCall("remove"),
        getAllCookieStores: cookieCall("getAllCookieStores"),
    };
}
if (asksFor("idle")) {
    const idleChanged = namedEvent("idle.onStateChanged");
    const listenForIdle = idleChanged.addListener;
    idleChanged.addListener = function (listener) {
        ask("idle.watch").catch(function () {});
        listenForIdle(listener);
    };
    waiting_namespaces.idle = {
        onStateChanged: idleChanged,
        queryState: method(function (seconds) { return ask("idle.queryState", { seconds }); }),
        setDetectionInterval(seconds) { ask("idle.watch", { seconds }).catch(function () {}); },
    };
}

// --- The names with fixed values ---------------------------------------------------
// Both browsers give each namespace the values its calls take, by name, and
// scripts read them as they start (the kinds of request a listener is for,
// the reasons a background is told it was installed).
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
    // A picture of the page in front, as the address of a PNG or a JPEG.
    captureVisibleTab: method(function (first, second) {
        const options = first !== null && typeof first === "object" ? first : second;
        return ask("tabs.captureVisibleTab", { window: typeof first === "number" ? first : undefined, options: options === null || options === undefined ? {} : options });
    }),
    captureTab: method(function (tabId, options) {
        return ask("tabs.captureVisibleTab", { tab: typeof tabId === "number" ? tabId : undefined,
            options: options === null || options === undefined ? {} : options });
    }),
    // The language a page says it is written in (its root element's
    // `lang`); "und" for a page that does not say, or that the extension
    // may not look into. (Nothing here reads the text to tell.)
    detectLanguage: method(function (tabId) {
        return inject({ api: "tabs", kind: "script", tab: typeof tabId === "number" ? tabId : undefined,
            sources: [{ code: "document.documentElement ? document.documentElement.lang : ''" }] }).then(function (said) {
            const language = gecko ? opened(said[0]) : said[0];
            return typeof language === "string" && language !== "" ? language : "und";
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
// (In Firefox a tab's picture is only for an extension that may read every
// page, and the one of the tab in front also for one the reader presses.)
if (gecko) {
    const from = manifest();
    const everywhere = [from.permissions, from.host_permissions].some(function (list) { return ArrayIsArray(list) && list.indexOf("<all_urls>") >= 0; });
    if (!everywhere)
        delete tabs.captureTab;
    if (!everywhere && !asksFor("activeTab"))
        delete tabs.captureVisibleTab;
}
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
    if (!gecko) {
        waiting_namespaces.declarativeNetRequest.RuleConditionKeys = names("urlFilter", "regexFilter", "isUrlFilterCaseSensitive", "initiatorDomains",
            "excludedInitiatorDomains", "requestDomains", "excludedRequestDomains", "topDomains", "excludedTopDomains", "domains", "excludedDomains",
            "resourceTypes", "excludedResourceTypes", "requestMethods", "excludedRequestMethods", "domainType", "tabIds", "excludedTabIds",
            "responseHeaders", "excludedResponseHeaders");
    }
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
    const begin = method(function (options) {
        // (Asked for in another way than a plain request, it would be
        // another file that came.)
        if (options !== null && typeof options === "object" && (options.method === "POST" || (options.body !== undefined && options.body !== null)))
            throw new Error_("downloads.download with a method or a body is not supported yet.");
        return ask("downloads.download", { options: options === undefined ? null : options });
    });
    // What Firefox says of options that are not what the call takes; it
    // throws it at whoever called.
    const wrongOptions = function (options) {
        const about = function (words) { return "Type error for parameter options (" + words + ") for downloads.download."; };
        if (options === null || typeof options !== "object")
            return "Incorrect argument types for downloads.download.";
        if (options.url === undefined || options.url === null)
            return about('Property "url" is required');
        try {
            new URL_(options.url);
        } catch (error) {
            return about("Error processing url: Error: " + options.url + " is not a valid URL.");
        }
        if (options.method !== undefined && options.method !== null && options.method !== "GET" && options.method !== "POST")
            return about("Error processing method: Invalid enumeration value " + JSONStringify(options.method));
        if (options.body !== undefined && options.body !== null && typeof options.body !== "string")
            return about("Error processing body: Expected string instead of " + JSONStringify(options.body));
        const headers = ArrayIsArray(options.headers) ? options.headers : [];
        for (let i = 0; i < headers.length; ++i) {
            for (const name of ["name", "value"]) {
                if (headers[i] === null || typeof headers[i] !== "object" || typeof headers[i][name] !== "string")
                    return about("Error processing headers." + i + ': Property "' + name + '" is required');
            }
        }
        return undefined;
    };
    waiting_namespaces.downloads = {
        download(...args) {
            const wrong = gecko ? wrongOptions(args[0]) : undefined;
            if (wrong !== undefined)
                throw new Error_(wrong);
            return begin(...args);
        },
        search: byQuery("search"),
        erase: byQuery("erase"),
        pause: byId("pause"),
        resume: byId("resume"),
        cancel: byId("cancel"),
        removeFile: byId("removeFile"),
        open: gecko && !asksFor("downloads.open") ? undefined : byId("open"),
        show: method(function (wanted) { return ask("downloads.show", { id: wanted }).then(function (shown) { return gecko ? shown : undefined; }); }),
        showDefaultFolder: method(function () { return ask("downloads.showDefaultFolder", {}).then(function () {}); }),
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
            if (parameters !== null && typeof parameters === "object" && ArrayIsArray(parameters.reasons) && parameters.reasons.length === 0)
                return Promise_.reject(new Error_("A `reason` must be provided."));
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
if (manifest().omnibox !== undefined && manifest().omnibox !== null) {
    // The address bar, once the extension's keyword is typed in it. The
    // listeners of a change are each given the function that sends rows.
    const rows = function (given) {
        if (!ArrayIsArray(given) || !given.every(function (row) {
                return row !== null && typeof row === "object" && typeof row.content === "string" && row.content !== ""
                    && typeof row.description === "string" && row.description !== "";
            }))
            throw new Error_("Error in invocation of omnibox.sendSuggestions: each suggestion needs a content and a description.");
        return given.map(function (row) { return { content: row.content, description: row.description, deletable: row.deletable === true }; });
    };
    const changed = makeEvent();
    named.set("omnibox.onInputChanged", ObjectAssign({}, changed, {
        fire(text, id) {
            return changed.fire(text, function (given) {
                callBack(ask("omnibox.sendSuggestions", { id, rows: rows(given) }), function () {});
            });
        },
    }));
    waiting_namespaces.omnibox = {
        DescriptionStyleType: names("url", "match", "dim"),
        OnInputEnteredDisposition: names("currentTab", "newForegroundTab", "newBackgroundTab"),
        setDefaultSuggestion: method(function (suggestion) {
            if (suggestion === null || typeof suggestion !== "object" || typeof suggestion.description !== "string")
                throw new Error_("Error in invocation of omnibox.setDefaultSuggestion: the suggestion needs a description.");
            return ask("omnibox.setDefaultSuggestion", { description: suggestion.description }).then(function () {});
        }),
        onInputStarted: namedEvent("omnibox.onInputStarted"),
        onInputChanged: changed.event,
        onInputEntered: namedEvent("omnibox.onInputEntered"),
        onInputCancelled: namedEvent("omnibox.onInputCancelled"),
        onDeleteSuggestion: namedEvent("omnibox.onDeleteSuggestion"),
    };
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
// The addresses of a host by its name, which only Firefox tells of.
if (gecko && asksFor("dns")) {
    const flagNames = ["allow_name_collisions", "bypass_cache", "canonical_name", "disable_ipv4", "disable_ipv6", "disable_trr", "offline",
        "priority_low", "priority_medium", "speculate"];
    waiting_namespaces.dns = {
        resolve: method(function (hostname, flags) {
            const plain = flags === undefined || flags === null;
            if (typeof hostname !== "string" || (!plain && !(ArrayIsArray(flags) && flags.every(function (flag) { return flagNames.indexOf(flag) >= 0; }))))
                throw new Error_("Incorrect argument types for dns.resolve.");
            return ask("dns.resolve", { hostname, flags: plain ? [] : flags });
        }),
    };
}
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
        // Sent into the documents there now, as scripting.executeScript's
        // are, in one of the worlds for user scripts.
        execute: askingMethod(function (injected) {
            const asked = injectionTarget(injected);
            if (!ArrayIsArray(injected.js) || injected.js.length === 0)
                throw new Error_("User script must specify at least one js source.");
            asked.kind = "script";
            asked.sources = injected.js.map(function (source) {
                if (given(source.code) === given(source.file))
                    throw new Error_("User script must specify exactly one of 'code' or 'file' as a js source.");
                return given(source.code) ? { code: String_(source.code) } : { file: String_(source.file) };
            });
            asked.world = injected.world === "MAIN" ? "MAIN" : "USER_SCRIPT";
            asked.worldId = given(injected.worldId) ? String_(injected.worldId) : null;
            asked.atStart = injected.injectImmediately === true;
            return inject(asked).then(injectionResults);
        }),
        ExecutionWorld: names("MAIN", "USER_SCRIPT"),
    };
    runtime.onUserScriptMessage = onUserScriptMessage.event;
    runtime.onUserScriptConnect = onUserScriptConnect.event;
}
// Firefox's older way to the same end: one script a call, which lasts
// until what the call answered with is told to unregister it.
if (gecko && manifest().manifest_version === 2) {
    const registering = function (name, word) {
        return function (options, metadata) {
            return ask(name + ".register", { options, metadata }).then(function (made) {
                let ended = false;
                return {
                    unregister: method(function () {
                        if (ended)
                            return Promise_.reject(new Error_(word + " script already unregistered"));
                        ended = true;
                        return ask(name + ".unregister", { id: made.id }).then(function () {});
                    }),
                };
            });
        };
    };
    const content = registering("contentScripts", "Content");
    waiting_namespaces.contentScripts = {
        register: method(function (options) { return content(options === undefined ? null : options); }),
    };
    // (The scripts themselves meet the extension's in "The page's own
    // objects" below.)
    if (given(manifest().user_scripts)) {
        const user = registering("userScripts", "User");
        // (What is wrong with the options themselves is thrown at once.)
        const register = method(user);
        const checked = function (options) {
            for (const name of ["js", "matches"]) {
                if (options === null || typeof options !== "object" || !given(options[name]))
                    throw new Error_("Type error for parameter userScriptOptions (Property \"" + name + "\" is required) for userScripts.register.");
            }
            const metadata = options.scriptMetadata;
            return register(options, metadata === undefined ? "null" : JSONStringify(metadata));
        };
        waiting_namespaces.userScripts = { register: checked };
    }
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
            // (One that holds another object by now, as lastError does, is
            // that one.)
            let known = kept.get(key);
            if (known === undefined || known.value !== value) {
                known = { value, seen: watched(value, path + "." + key, told) };
                kept.set(key, known);
            }
            return known.seen;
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
    : { runtime, i18n, storage, permissions, extension, tabs, windows, action, browserAction: action, pageAction, scripting, management, dom };
if (!bridge.content)
    ObjectAssign(api, waiting_namespaces);
if (bridge.content) {
    for (const name of ["getPlatformInfo", "getBrowserInfo", "openOptionsPage", "setUninstallURL", "reload", "connectNative", "sendNativeMessage",
        "onInstalled", "onStartup", "onSuspend", "onSuspendCanceled", "onUpdateAvailable", "onConnectExternal", "onMessageExternal"])
        delete runtime[name];
}
// The extension's service worker and its pages, as each has the other
// (Service Workers §3 and §4): messages go by the host's posts
// (bindings/ExtensionPosts.cpp), and the pages' requests for the extension's
// own addresses are put to the worker as `fetch` events (ext/Requests.h).
const clientName = global.crypto !== undefined && global.crypto.randomUUID !== undefined ? global.crypto.randomUUID() : String(Math.random());
function hasServiceWorker()
{
    const background = manifest().background;
    return background !== null && typeof background === "object" && typeof background.service_worker === "string";
}
function workerFace(scriptURL)
{
    const face = new EventTarget_();
    return ObjectAssign(face, {
        scriptURL, state: "activated", onstatechange: null, onerror: null,
        postMessage(message, transfer) { bridge.post("worker", clientName, message, transfer); },
    });
}
function registrationOf(worker)
{
    return ObjectAssign(new EventTarget_(), {
        scope: base, active: worker, installing: null, waiting: null, updateViaCache: "imports", onupdatefound: null,
        update() { return Promise_.resolve(this); },
        unregister() { return Promise_.resolve(false); },
    });
}
// `message` is the value and its ports, or nothing for one that could not
// be read.
function deliverPost(target, source, message)
{
    const event = message.length === 0 ? new MessageEvent_("messageerror") : new MessageEvent_("message", { data: message[0], ports: message[1], origin: base.slice(0, -1) });
    ObjectDefineProperty(event, "source", { value: source, configurable: true });
    event.waitUntil = function () {};
    target.dispatchEvent(event);
}
function deliverFetch(asked)
{
    const answer = function (response) { tell("worker.answer", { reply: asked.reply, response }); };
    const init = { method: asked.method, headers: asked.headers };
    if (asked.body !== undefined && asked.method !== "GET" && asked.method !== "HEAD")
        init.body = bytesFromBase64(asked.body);
    let given;
    try {
        const request = new Request_(asked.url, init);
        const own = function (object, name, value) { ObjectDefineProperty(object, name, { value, enumerable: true, configurable: true }); };
        own(request, "destination", asked.destination);
        // (The fragment, which the address a script gives a Request keeps too.)
        own(request, "url", asked.url);
        if (asked.destination === "document" || asked.destination === "iframe")
            own(request, "mode", "navigate");
        const event = new Event_("fetch", { cancelable: true });
        own(event, "request", request);
        own(event, "clientId", "");
        own(event, "resultingClientId", "");
        own(event, "preloadResponse", Promise_.resolve(undefined));
        event.waitUntil = function () {};
        event.respondWith = function (response) {
            if (given !== undefined)
                throw new global.DOMException("The fetch event has already been responded to.", "InvalidStateError");
            given = Promise_.resolve(response);
            event.stopImmediatePropagation();
        };
        global.dispatchEvent(event);
    } catch (error) {
        console_.error(error);
    }
    if (given === undefined) {
        answer(null); // the package's to answer
        return;
    }
    given.then(async function (response) {
        const bytes = new Uint8Array_(await response.arrayBuffer());
        answer({ status: response.type === "error" ? 0 : response.status, statusText: response.statusText, headers: [...response.headers],
            body: ReflectApply(bytesToBase64, bytes, []) });
    }).catch(function (error) {
        console_.error(error);
        answer({ status: 0 });
    });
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
    // The extension's pages, as the worker writes to them.
    const clientOf = function (name, url) {
        return {
            id: name, url, type: "window", frameType: "top-level", focused: false, visibilityState: "visible",
            postMessage(message, transfer) { bridge.post(name, "worker", message, transfer); },
            focus() { return Promise_.resolve(this); },
        };
    };
    define("clients", {
        claim() { return Promise_.resolve(); },
        matchAll(wanted) {
            const windows = wanted === undefined || wanted === null || wanted.type === undefined || wanted.type === "window" || wanted.type === "all";
            return Promise_.resolve(windows ? bridge.clients().map(function (one) { return clientOf(one[0], one[1]); }) : []);
        },
        get(name) {
            const found = bridge.clients().filter(function (one) { return one[0] === String(name); })[0];
            return Promise_.resolve(found === undefined ? undefined : clientOf(found[0], found[1]));
        },
        openWindow(address) { return ask("tabs.create", { props: { url: String(address) } }).then(function () { return null; }); },
    });
    const self_ = workerFace(workerAddress);
    define("serviceWorker", self_);
    define("registration", registrationOf(self_));
    // A worker has no storage of the page's kind, and scripts written for
    // one put their own in its place: the names are theirs to give.
    define("localStorage", undefined);
    define("sessionStorage", undefined);
    // What a script asks to find out that it is in a service worker.
    define("ServiceWorkerGlobalScope", global.constructor);
    define("WorkerGlobalScope", global.constructor);
    // The events a page's global has no handlers for. The host puts requests
    // to the worker only once it listens for them.
    const listen = global.addEventListener;
    let listening = false;
    const hearFetch = function () {
        if (!listening) {
            listening = true;
            tell("worker.listen", {});
        }
    };
    define("addEventListener", function addEventListener(type, ...rest) {
        if (String(type) === "fetch")
            hearFetch();
        return ReflectApply(listen, global, [type, ...rest]);
    });
    for (const name of ["install", "activate", "fetch"]) {
        let handler = null;
        ReflectApply(listen, global, [name, function (event) {
            if (handler !== null)
                ReflectApply(handler, global, [event]);
        }]);
        ObjectDefineProperty(global, "on" + name, {
            get() { return handler; },
            set(value) {
                handler = typeof value === "function" ? value : null;
                if (handler !== null && name === "fetch")
                    hearFetch();
            },
            enumerable: true, configurable: true,
        });
    }
    global.addEventListener("load", function () {
        for (const name of ["install", "activate"]) {
            const event = new Event_(name);
            event.waitUntil = function () {};
            // (Which requests never need the worker: every one is put to it.)
            if (name === "install")
                event.addRoutes = function () { return Promise_.resolve(); };
            global.dispatchEvent(event);
        }
        bridge.receive("worker", workerAddress, function (from, ...message) {
            deliverPost(global, clientOf(from, (bridge.clients().filter(function (one) { return one[0] === from; })[0] || ["", ""])[1]), message);
        });
    }, { once: true });
} else if (!bridge.content && !bridge.userScript && !bridge.background && !gecko && hasServiceWorker()) {
    // A page of an extension with a service worker is that worker's from the
    // start.
    const worker = workerFace(urlOf(String(manifest().background.service_worker)));
    const registration = registrationOf(worker);
    const ready = Promise_.resolve(registration);
    const container = new EventTarget_();
    let onmessage = null;
    container.addEventListener("message", function (event) {
        if (onmessage !== null)
            ReflectApply(onmessage, container, [event]);
    });
    ObjectDefineProperty(container, "onmessage", {
        get() { return onmessage; },
        set(value) { onmessage = typeof value === "function" ? value : null; },
        enumerable: true, configurable: true,
    });
    ObjectAssign(container, {
        controller: worker, ready, oncontrollerchange: null, onmessageerror: null,
        startMessages() {},
        register() { return Promise_.resolve(registration); },
        getRegistration() { return Promise_.resolve(registration); },
        getRegistrations() { return Promise_.resolve([registration]); },
    });
    ObjectDefineProperty(global.navigator, "serviceWorker", { value: container, enumerable: true, configurable: true });
    bridge.receive(clientName, String(global.location.href), function (from, ...message) { deliverPost(container, worker, message); });
}

// --- The page's own objects --------------------------------------------------------
// Firefox lets a content script past its own view of the page, at what the
// page's scripts made (js/xpconnect in its source is the model): `node.wrappedJSObject`
// and `window.wrappedJSObject`, and back by XPCNativeWrapper(value); objects
// made for the page by cloneInto and createObjectIn; functions the page may
// call by exportFunction.
//
// The page must never come by an object of the extension's: with one it has
// that object's constructor, and by it a script that runs as the extension.
// So neither side holds the other's. The content script has a proxy
// (`waived`) for each of the page's objects; what it hands the page through
// one is the page's own already, or a node, or nothing but an empty object.
//
// The same stands between the extension's script and a user script of
// version 2's userScripts, which has a world to itself: `place` is the page,
// or such a world, and what the extension's script has of either is a proxy.
function pageAccess()
{
    const WeakMap_ = WeakMap;
    const ReflectOwnKeys = Reflect.ownKeys;
    const ReflectSet = Reflect.set;
    const ReflectHas = Reflect.has;
    const ReflectDelete = Reflect.deleteProperty;
    const ReflectConstruct = Reflect.construct;
    const ReflectGetPrototypeOf = Reflect.getPrototypeOf;
    const ReflectSetPrototypeOf = Reflect.setPrototypeOf;
    const ReflectDefineProperty = Reflect.defineProperty;
    const ReflectGetOwnPropertyDescriptor = Reflect.getOwnPropertyDescriptor;
    const ObjectPrototype = Object.prototype;
    const ArrayPrototype = Array.prototype;
    const { get: weakGet, set: weakSet, has: weakHas } = WeakMap.prototype;
    const bind = Function.prototype.bind;
    const kept = function () {
        const map = new WeakMap_();
        return {
            get(key) { return ReflectApply(weakGet, map, [key]); },
            set(key, value) { ReflectApply(weakSet, map, [key, value]); },
            has(key) { return ReflectApply(weakHas, map, [key]); },
        };
    };
    const isObject = function (value) { return (typeof value === "object" && value !== null) || typeof value === "function"; };
    const places = kept(); // a proxy -> the place its object is of
    const isProxy = function (value) { return isObject(value) && places.has(value); };

// What the extension's script has of one place. `how` is what the place is
// made with: `toThere` and `toOwn` take a node, an event or a window (and
// what else both sides have) across; `clone` makes a copy there; `make` an
// empty object or array; `makeFunction` a function that calls one of ours.
// `apart` is set for a user script's world.
function makePlace(how)
{
    const proxies = kept(); // the page's object -> the content script's proxy for it
    const views = kept(); // the same, for one seen without what its script did to it (`see`)
    const raws = kept(); // and back
    const opaques = kept(); // an object of ours -> the empty one the page was given for it
    const hidden = kept(); // and back

    // A value of ours as the page may have it.
    const expose = function (value) {
        if (!isObject(value))
            return value;
        if (raws.has(value))
            return raws.get(value);
        const theirs = how.toThere(value);
        if (theirs !== value)
            return theirs;
        if (!opaques.has(value)) {
            const empty = ObjectFreeze(how.make(false));
            opaques.set(value, empty);
            hidden.set(empty, value);
        }
        return opaques.get(value);
    };
    // Whether it is one the place may have as it is.
    const accessible = function (value) { return !isObject(value) || raws.has(value) || how.toThere(value) !== value; };
    // A value put into an object of the place's: a user script's takes none
    // that it could not have.
    const placed = function (value) {
        if (how.apart && !accessible(value))
            throw new Error_("Not allowed to define cross-origin object as property on [object Object] XrayWrapper");
        return expose(value);
    };
    const exposeAll = function (list) {
        const out = [];
        for (let i = 0; i < list.length; ++i)
            ObjectDefineProperty(out, i, { value: expose(list[i]), writable: true, enumerable: true, configurable: true });
        return out;
    };
    // Whether an error is one of this world's own: the engine's, thrown on
    // the way to the page (too deep a call, say). No object of the page's
    // has this world's Object.prototype above it.
    const isOurs = function (error) {
        try {
            for (let at = error, steps = 0; isObject(at) && steps < 100; at = ReflectGetPrototypeOf(at), ++steps) {
                if (at === ObjectPrototype)
                    return true;
            }
        } catch (thrown) {
            return false;
        }
        return false;
    };
    // What the page's code throws is the page's too.
    const inPage = function (act) {
        try {
            return act();
        } catch (error) {
            throw isOurs(error) ? error : found(error);
        }
    };
    // What is read from an object of the page's is the page's own view
    // still; from a user script's, a node or a window is ours.
    const found = function (raw) { return how.apart ? arrive(raw) : waive(raw); };
    const described = function (property, through) {
        if (property === undefined)
            return undefined;
        const out = { __proto__: null, enumerable: property.enumerable, configurable: true };
        if ("value" in property) {
            out.value = through(property.value);
            out.writable = property.writable;
        } else {
            out.get = through(property.get);
            out.set = through(property.set);
        }
        return out;
    };
    const handlerFor = function (raw, through) {
        return {
            __proto__: null,
            get(target, key, receiver) {
                if (key === "wrappedJSObject")
                    return waive(raw);
                return through(inPage(function () { return ReflectGet(raw, key, raw); }));
            },
            set(target, key, value) {
                const theirs = placed(value);
                return inPage(function () { return ReflectSet(raw, key, theirs, raw); });
            },
            has(target, key) { return inPage(function () { return ReflectHas(raw, key); }); },
            deleteProperty(target, key) { return inPage(function () { return ReflectDelete(raw, key); }); },
            ownKeys() { return inPage(function () { return ReflectOwnKeys(raw); }); },
            getPrototypeOf() { return through(inPage(function () { return ReflectGetPrototypeOf(raw); })); },
            setPrototypeOf(target, prototype) {
                const theirs = expose(prototype);
                return inPage(function () { return ReflectSetPrototypeOf(raw, theirs); });
            },
            isExtensible() { return true; },
            preventExtensions() { return false; },
            getOwnPropertyDescriptor(target, key) {
                const property = described(inPage(function () { return ReflectGetOwnPropertyDescriptor(raw, key); }), through);
                // (The proxy's own array has a length that cannot be taken away.)
                if (property !== undefined && key === "length" && ArrayIsArray(target))
                    property.configurable = false;
                return property;
            },
            defineProperty(target, key, wanted) {
                const theirs = { __proto__: null };
                for (const part of ["enumerable", "configurable", "writable"]) {
                    if (part in wanted)
                        theirs[part] = wanted[part];
                }
                for (const part of ["value", "get", "set"]) {
                    if (part in wanted)
                        theirs[part] = placed(wanted[part]);
                }
                return inPage(function () { return ReflectDefineProperty(raw, key, theirs); });
            },
            apply(target, on, list) {
                const self = expose(on);
                const theirs = exposeAll(list);
                return through(inPage(function () { return ReflectApply(raw, self, theirs); }));
            },
            construct(target, list) {
                const theirs = exposeAll(list);
                return through(inPage(function () { return ReflectConstruct(raw, theirs); }));
            },
        };
    };
    const made = function (raw, handler, into) {
        const target = typeof raw === "function" ? ReflectApply(bind, function () {}, []) : ArrayIsArray(raw) ? [] : {};
        const proxy = new Proxy_(target, handler);
        into.set(raw, proxy);
        raws.set(proxy, raw);
        places.set(proxy, place);
        return proxy;
    };
    // An object or an array of a user script's as the extension's script is
    // handed it: the data it holds itself, and otherwise what such an object
    // has before a script changes it. Its functions and accessors are not
    // seen, and nothing of a proxy is; `wrappedJSObject` has the rest.
    const viewOf = function (raw, kind) {
        const list = ArrayIsArray(raw);
        const above = list && kind !== "proxy" ? ArrayPrototype : ObjectPrototype;
        const base = handlerFor(raw, arrive);
        const own = function (key) { return kind === "proxy" ? undefined : ReflectGetOwnPropertyDescriptor(raw, key); };
        const shown = function (property) { return property !== undefined && "value" in property && typeof property.value !== "function"; };
        const handler = {
            __proto__: null,
            get(target, key) {
                if (key === "wrappedJSObject")
                    return waive(raw);
                const property = own(key);
                return shown(property) ? arrive(property.value) : above[key];
            },
            has(target, key) {
                return shown(own(key)) || key in above;
            },
            ownKeys() {
                if (kind === "proxy")
                    return list ? ["length"] : [];
                const out = [];
                for (const key of ReflectOwnKeys(raw)) {
                    if (shown(own(key)))
                        ObjectDefineProperty(out, out.length, { value: key, writable: true, enumerable: true, configurable: true });
                }
                return out;
            },
            getPrototypeOf() { return arrive(kind === "proxy" ? how.objectPrototype : ReflectGetPrototypeOf(raw)); },
            getOwnPropertyDescriptor(target, key) {
                if (kind === "proxy")
                    return list && key === "length" ? { value: 0, writable: true, enumerable: false, configurable: false } : undefined;
                return shown(own(key)) ? base.getOwnPropertyDescriptor(target, key) : undefined;
            },
        };
        for (const name of ["set", "deleteProperty", "setPrototypeOf", "isExtensible", "preventExtensions", "defineProperty"])
            handler[name] = base[name];
        return handler;
    };
    const see = function (raw) {
        if (views.has(raw))
            return views.get(raw);
        const kind = bridge.kindOf(raw);
        return made(raw, kind === "other" ? handlerFor(raw, arrive) : viewOf(raw, kind), views);
    };
    // What is had from a user script's object by way of `wrappedJSObject`.
    const onward = function (raw) {
        if (!isObject(raw))
            return raw;
        const own = how.toOwn(raw);
        return own !== raw ? own : waive(raw);
    };
    // One of the page's values as the content script may have it.
    function waive(raw)
    {
        if (!isObject(raw))
            return raw;
        if (hidden.has(raw))
            return hidden.get(raw);
        return proxies.has(raw) ? proxies.get(raw) : made(raw, handlerFor(raw, how.apart ? onward : waive), proxies);
    }
    // One of the page's values as a function of ours is handed it: a node or
    // a window as this world has it.
    const arrive = function (raw) {
        if (!isObject(raw))
            return raw;
        const own = how.toOwn(raw);
        return own !== raw ? own : hidden.has(raw) ? hidden.get(raw) : how.apart ? see(raw) : waive(raw);
    };
    const arriveAll = function (list) {
        const out = [];
        for (let i = 0; i < list.length; ++i)
            ObjectDefineProperty(out, i, { value: arrive(list[i]), writable: true, enumerable: true, configurable: true });
        return out;
    };
    const functionForPage = function (call) {
        return how.makeFunction(function (on, list) { return expose(ReflectApply(call, arrive(on), arriveAll(list))); }, call.length);
    };
    const rawTarget = function (target) {
        const raw = expose(target);
        if (hidden.has(raw))
            throw new Error_("Permission denied to create an object in the target scope");
        return raw;
    };
    const defineIn = function (target, name, raw) {
        const at = rawTarget(target);
        inPage(function () { return ReflectDefineProperty(at, name, { __proto__: null, value: raw, writable: true, enumerable: true, configurable: true }); });
    };
    const plain = function (value) {
        if (ArrayIsArray(value))
            return true;
        const above = ReflectGetPrototypeOf(value);
        return above === ObjectPrototype || above === null;
    };
    const copied = function (value, options, seen) {
        if (isProxy(value) && !raws.has(value) && typeof value !== "function" && !ArrayIsArray(value) && ReflectApply(ObjectPrototype.toString, value, []) !== "[object Object]")
            return how.clone(settled(value));
        if (typeof value === "function" && !raws.has(value)) {
            if (!options.cloneFunctions)
                throw new Error_("Permission denied to pass a Function via structured clone");
            return functionForPage(value);
        }
        if (!isObject(value))
            return value;
        if (raws.has(value))
            return how.clone(how.apart ? settled(value) : raws.get(value));
        if (seen.has(value))
            return seen.get(value);
        const theirs = how.toThere(value);
        if (theirs !== value) {
            if (!options.wrapReflectors)
                throw new Error_("Encountered unsupported value type writing stack-scoped structured clone");
            return theirs;
        }
        const list = ArrayIsArray(value);
        const above = ReflectGetPrototypeOf(value);
        if (!list && above !== ObjectPrototype && above !== null && ReflectApply(ObjectPrototype.toString, value, []) !== "[object Object]")
            return how.clone(value);
        const out = how.make(list);
        seen.set(value, out);
        if (list)
            ReflectSet(out, "length", value.length);
        for (const key of ObjectKeys(value))
            ReflectDefineProperty(out, key, { __proto__: null, value: copied(value[key], options, seen), writable: true, enumerable: true, configurable: true });
        return out;
    };
    const place = {
        raws, accessible, expose, waive, see, arrive, arriveAll,
        // (By how much of it the page still sees, for one on its way out.)
        cloned(proxy) { return bridge.unclone(how.cloneOf(raws.get(proxy))); },
        cloneInto(value, target, options) {
            rawTarget(target);
            return waive(copied(value, options === null || typeof options !== "object" ? {} : options, kept()));
        },
        exportFunction(call, target, options) {
            rawTarget(target);
            const made = raws.has(call) ? raws.get(call) : functionForPage(call);
            if (options !== null && typeof options === "object" && options.defineAs !== undefined)
                defineIn(target, options.defineAs, made);
            return waive(made);
        },
        createObjectIn(target, options) {
            rawTarget(target);
            const made = how.make(false);
            if (options !== null && typeof options === "object" && options.defineAs !== undefined)
                defineIn(target, options.defineAs, made);
            return waive(made);
        },
    };
    return place;
}

    const page = makePlace({
        apart: false,
        toThere: bridge.toPage,
        toOwn: bridge.toOwn,
        clone: bridge.cloneToPage,
        cloneOf: bridge.clone,
        make: bridge.newInPage,
        makeFunction: bridge.functionInPage,
    });
    const { raws, waive, arrive } = page;
    const placeOf = function (target) {
        if (!isObject(target))
            throw new Error_("Permission denied: the target scope is not an object");
        return isProxy(target) ? places.get(target) : page;
    };
    const plain = function (value) {
        if (ArrayIsArray(value))
            return true;
        const above = ReflectGetPrototypeOf(value);
        return above === ObjectPrototype || above === null;
    };
    const define = function (name, value) {
        ObjectDefineProperty(global, name, { value, writable: true, enumerable: false, configurable: true });
    };
    // A value on its way to be cloned, with a copy in the place of each of
    // the page's objects: a proxy cannot be cloned.
    settled = function (value) {
        const seen = kept();
        const holds = function (one) {
            if (!isObject(one))
                return false;
            if (isProxy(one))
                return true;
            if (seen.has(one) || !plain(one))
                return false;
            seen.set(one, true);
            for (const key of ObjectKeys(one)) {
                if (holds(one[key]))
                    return true;
            }
            return false;
        };
        if (!holds(value))
            return value;
        const made = kept();
        const copy = function (one) {
            if (!isObject(one))
                return one;
            if (isProxy(one))
                return places.get(one).cloned(one);
            if (made.has(one) || !plain(one))
                return made.has(one) ? made.get(one) : one;
            const out = ArrayIsArray(one) ? [] : {};
            made.set(one, out);
            for (const key of ObjectKeys(one))
                ObjectDefineProperty(out, key, { value: copy(one[key]), writable: true, enumerable: true, configurable: true });
            return out;
        };
        return copy(value);
    };
    // (A user script has none of these but what its extension gives it.)
    if (!bridge.userScript) {
        define("cloneInto", function cloneInto(value, target, options) { return placeOf(target).cloneInto(value, target, options); });
        define("exportFunction", function exportFunction(call, target, options) {
            if (typeof call !== "function")
                throw new Error_("First argument must be a function");
            return placeOf(target).exportFunction(call, target, options);
        });
        define("createObjectIn", function createObjectIn(target, options) { return placeOf(target).createObjectIn(target, options); });
    }
    const native = function XPCNativeWrapper(value) { return isObject(value) && raws.has(value) ? arrive(raws.get(value)) : value; };
    native.unwrap = function unwrap(value) {
        const raw = isObject(value) && !raws.has(value) ? bridge.toPage(value) : value;
        return raw === value ? value : waive(raw);
    };
    define("XPCNativeWrapper", native);
    // (On everything this world has its own view of: nodes and windows are
    // event targets, and events are not.)
    const waived = {
        get() {
            const theirs = isObject(this) ? bridge.toPage(this) : this;
            return theirs === this ? undefined : waive(theirs);
        },
        set(value) { ObjectDefineProperty(this, "wrappedJSObject", { value, writable: true, enumerable: true, configurable: true }); },
        enumerable: false,
        configurable: true,
    };
    ObjectDefineProperty(global.EventTarget.prototype, "wrappedJSObject", waived);
    ObjectDefineProperty(global.Event.prototype, "wrappedJSObject", waived);
    ObjectDefineProperty(global, "wrappedJSObject", { get() { return waive(bridge.pageWindow()); }, enumerable: false, configurable: true });

    // --- User scripts, and the script that prepares their worlds ---
    // (child/ext-userScripts-content.js in Firefox's source is the model.)
    // What a user script's world hands the extension's world, and no script:
    // functions that make things here. One of the extension's calls that
    // fails here is told as [true, what is thrown], so that no error of its
    // world comes along.
    if (bridge.userScript) {
        const outcome = function (told) {
            if (told[0])
                throw told[1];
            return told[1];
        };
        const calling = function (call, length) {
            const made = function (...list) {
                let told;
                try {
                    told = call(this, list);
                } catch (error) {
                    throw new Error_("An unexpected apiScript error occurred");
                }
                return outcome(told);
            };
            ObjectDefineProperty(made, "name", { value: "" });
            ObjectDefineProperty(made, "length", { value: length });
            return made;
        };
        bridge.openWorld({
            window: global.window,
            objectPrototype: ObjectPrototype,
            isWaived(value) { return raws.has(value); },
            pageOf(value) { return raws.has(value) ? raws.get(value) : bridge.toPage(value); },
            waive,
            own: bridge.toOwn,
            clone(value) { return bridge.clone(settled(value)); },
            unclone: bridge.unclone,
            make(list) { return list ? [] : {}; },
            calling,
            error(words) { return new Error_(words); },
            later(begin) { return new Promise_(function (resolve, reject) { begin(resolve, reject); }); },
            // A property that is worked out when it is first read.
            lazy(object, name, work) {
                const settle = function (on, value) {
                    ReflectDefineProperty(on, name, { __proto__: null, value, writable: true, enumerable: true, configurable: true });
                };
                ReflectDefineProperty(object, name, {
                    __proto__: null,
                    get: calling(function () {
                        const told = work();
                        if (!told[0])
                            settle(object, told[1]);
                        return told;
                    }, 0),
                    set(value) { settle(object, value); },
                    enumerable: true,
                    configurable: true,
                });
            },
        });
        return;
    }
    const prepares = manifest().manifest_version === 2 && given(manifest().user_scripts) && given(manifest().user_scripts.api_script);
    if (!prepares)
        return;
    const beforeScript = makeEvent();
    api.userScripts = { onBeforeScript: beforeScript.event };
    const PromiseThen = Promise.prototype.then;
    const worlds = kept();
    const worldOf = function (theirs) {
        if (worlds.has(theirs))
            return worlds.get(theirs);
        const place = makePlace({
            apart: true,
            // One of the page's objects is the page's for both; a node or a
            // window each has as its own.
            toThere(value) {
                if (raws.has(value))
                    return theirs.waive(raws.get(value));
                const pages = bridge.toPage(value);
                return pages === value ? value : theirs.own(pages);
            },
            toOwn(value) {
                const pages = theirs.pageOf(value);
                return pages === value ? value : theirs.isWaived(value) ? waive(pages) : bridge.toOwn(pages);
            },
            clone(value) { return theirs.unclone(bridge.clone(value)); },
            cloneOf: theirs.clone,
            objectPrototype: theirs.objectPrototype,
            make: theirs.make,
            makeFunction(call, length) {
                return theirs.calling(function (on, list) {
                    try {
                        return [false, call(on, list)];
                    } catch (error) {
                        return [true, thrown(error)];
                    }
                }, length);
            },
        });
        // An error of the extension's own is not for the user script to see.
        const thrown = function (error) {
            if (place.accessible(error))
                return place.expose(error);
            console_.error(error);
            return theirs.error("An unexpected apiScript error occurred");
        };
        const answered = function (value) {
            return place.accessible(value) ? [false, place.expose(value)] : [true, theirs.error("Return value not accessible to the userScript")];
        };
        const exportFunction = function (call) {
            return theirs.calling(function (on, list) {
                let value;
                try {
                    value = ReflectApply(call, undefined, place.arriveAll(list));
                } catch (error) {
                    return [true, thrown(error)];
                }
                if (place.accessible(value))
                    return answered(value);
                // A promise of the extension's: one of the user script's,
                // that ends as it does. (Asked of the value without a look
                // at it, which a proxy would hear of.)
                let resolve, reject;
                try {
                    ReflectApply(PromiseThen, value, [
                        function (result) {
                            const told = answered(result);
                            (told[0] ? reject : resolve)(told[1]);
                        },
                        function (error) { reject(thrown(error)); },
                    ]);
                } catch (error) {
                    return answered(value);
                }
                return [false, theirs.later(function (ends, fails) {
                    resolve = ends;
                    reject = fails;
                })];
            }, call.length);
        };
        const entriesOf = function (value) {
            const out = [];
            for (const key of ObjectKeys(value)) {
                const property = ObjectGetOwnPropertyDescriptor(value, key);
                if (property !== undefined && "value" in property)
                    out.push([key, property.value]);
            }
            return out;
        };
        const lazily = function (value, into) {
            for (const [key, held] of entriesOf(value)) {
                theirs.lazy(into, key, function () {
                    try {
                        return [false, exported(held)];
                    } catch (error) {
                        return [true, theirs.error("Error accessing disallowed property \"" + key + "\"")];
                    }
                });
            }
            return into;
        };
        // A value as the user script may have it: its object, not our proxy.
        const exported = function (value) {
            if (place.accessible(value))
                return place.expose(value);
            if (typeof value === "function")
                return exportFunction(value);
            if (ArrayIsArray(value)) {
                const out = theirs.make(true);
                ReflectSet(out, "length", value.length);
                for (const [key, held] of entriesOf(value)) {
                    let theirsToo;
                    try {
                        theirsToo = exported(held);
                    } catch (error) {
                        throw new Error_("Error accessing disallowed element at index \"" + key + "\"");
                    }
                    ReflectDefineProperty(out, key, { __proto__: null, value: theirsToo, writable: true, enumerable: true, configurable: true });
                }
                return out;
            }
            const kind = ReflectApply(ObjectPrototype.toString, value, []);
            if (kind !== "[object Object]")
                throw new Error_(kind.slice(8, -1) + " cannot be exported to the userScript");
            return lazily(value, theirs.make(false));
        };
        const made = {
            scriptFor(metadata) {
                return {
                    metadata: JSONParse(metadata),
                    defineGlobals(source) {
                        if (!isObject(source) || typeof source === "function" || ArrayIsArray(source) || ReflectApply(ObjectPrototype.toString, source, []) !== "[object Object]")
                            throw new Error_("Invalid sourceObject type, plain object expected.");
                        lazily(source, theirs.window);
                    },
                    export(value) { return place.arrive(exported(value)); },
                    global: place.see(theirs.window),
                };
            },
        };
        worlds.set(theirs, made);
        return made;
    };
    bridge.hearUserScripts(function (metadata, theirs) { beforeScript.fire(worldOf(theirs).scriptFor(metadata)); });
}
if (gecko && bridge.pageWindow !== undefined)
    pageAccess();

// A window's or a frame element's place, as the API names it elsewhere.
if (!bridge.userScript) {
    const frameOf = function (target) {
        const frame = bridge.frameOf(target);
        if (frame === undefined)
            throw new Error_("Invalid argument: target is not a valid window or frame element.");
        return frame;
    };
    runtime.getVersion = function getVersion() { return manifest().version; };
    if (gecko) {
        ObjectAssign(runtime, {
            getFrameId(target) { return frameOf(target)[0]; },
            getDocumentId(target) {
                const name = frameOf(target)[1];
                if (name === "")
                    throw new Error_("Could not determine document for target.");
                return name;
            },
        });
    }
}

// The test API, which both browsers have in their test runs alone and which
// is here only while a harness listens (Store::set_test_listener): what a
// test extension finds out is said to the harness, and what the harness
// says is heard as test.onMessage.
function testApi()
{
    const strange = function (value) { return value === undefined || (typeof value === "number" && value - value !== 0); };
    const kind = function (value) { return ReflectApply(Object.prototype.toString, value, []).slice(8, -1); };
    const comparable = function (key, value) {
        if (typeof value === "object" && value !== null && !ArrayIsArray(value)) {
            if (kind(value) !== "Object")
                throw new Error_("Unsupported obj type: " + kind(value));
            const sorted = {};
            for (const name of ObjectKeys(value).sort())
                sorted[name] = value[name];
            return sorted;
        }
        return strange(value) ? "#NOT_JSON_SERIALIZABLE#" + value : value;
    };
    const plain = function (value) {
        return !strange(value) && (typeof value !== "object" || value === null || ArrayIsArray(value) || kind(value) === "Object");
    };
    const shownAs = function (value) {
        try {
            return plain(value) ? JSONStringify(value, function (key, held) { return plain(held) ? held : String_(held); }) : String_(value);
        } catch (error) {
            return "<unknown>";
        }
    };
    // (JSON has no undefined; what a harness reads back as one is named.)
    const crossing = function (key, value) { return value === undefined ? { "$undefined": true } : value; };
    const say = function (what) {
        bridge.call("test.say", JSONStringify(what, crossing));
    };
    let lastFailure;
    const result = function (pass, message) {
        const words = message === undefined || message === null ? "Assertion " + (pass ? "PASS" : "FAIL") : String_(message);
        if (!pass)
            lastFailure = words;
        say({ kind: "result", pass: !!pass, message: words, where: pass ? "" : String_(new Error_().stack) });
    };
    const compared = function (pass, message, expected, actual) {
        result(pass, message + " - Expected: " + expected + ", Actual: " + actual);
    };
    const matches = function (error, expected) {
        if (typeof expected === "function")
            return expected(error);
        if (typeof error !== "object" || error === null || typeof error.message !== "string")
            return false;
        return typeof expected === "string" ? error.message === expected : !!expected && expected.test(error.message);
    };
    const heardFrom = namedEvent("test.onMessage");
    const wrapped = new Map_();
    const tasks = [];
    let running = false;
    let unnamed = 0;
    if (bridge.background)
        global.addEventListener("load", function () { say({ kind: "started" }); }, { once: true });
    return {
        withHandlingUserInput(callback) {
            bridge.act();
            bridge.call("test.act", "{}");
            callback();
        },
        sendMessage(...args) { say({ kind: "message", args }); },
        notifyPass(message) { say({ kind: "done", pass: true, message }); },
        notifyFail(message) { say({ kind: "done", pass: false, message }); },
        log(message) { say({ kind: "log", message: String_(message) }); },
        fail(message) { result(false, message); },
        succeed(message) { result(true, message); },
        assertTrue(value, message) { result(value, message); },
        assertFalse(value, message) { result(!value, message); },
        assertDeepEq(expected, actual, message) {
            bridge.clone(settled(expected));
            bridge.clone(settled(actual));
            compared(JSONStringify(actual, comparable) === JSONStringify(expected, comparable), message, shownAs(expected), shownAs(actual));
        },
        assertEq(expected, actual, message) {
            const equal = expected === actual;
            const wanted = String_(expected);
            const had = String_(actual);
            compared(equal, message, wanted, !equal && wanted === had ? had + " (different)" : had);
        },
        assertRejects(promise, expected, message) {
            const more = message ? ": " + message : "";
            return Promise_.resolve(promise).then(function () {
                result(false, "Promise resolved, expected rejection '" + shownAs(expected) + "'" + more);
            }, function (error) {
                result(matches(error, expected), "Promise rejected, expecting rejection to match '" + shownAs(expected) + "', got '" + shownAs(error) + "'" + more);
            });
        },
        assertThrows(call, expected, message) {
            const more = message ? ": " + message : "";
            if (!expected)
                throw new Error_("Missing required expectedError");
            try {
                call();
            } catch (error) {
                result(matches(error, expected), "Function threw, expecting error to match '" + shownAs(expected) + "', got '" + shownAs(error) + "'" + more);
                return;
            }
            result(false, "Function did not throw, expected error '" + shownAs(expected) + "'" + more);
        },
        async runTests(more) {
            tasks.push(...more);
            if (running)
                return;
            running = true;
            try {
                while (tasks.length > 0) {
                    const task = tasks.shift();
                    const name = task.name || "unnamed_test_" + ++unnamed;
                    lastFailure = undefined;
                    try {
                        await task();
                    } catch (error) {
                        lastFailure = "Exception running " + name + ": " + (error && error.message);
                    }
                    say({ kind: "task", name, pass: lastFailure === undefined, message: lastFailure === undefined ? name + " PASS" : lastFailure, left: tasks.length });
                }
            } finally {
                tasks.length = 0;
                running = false;
            }
        },
        onMessage: {
            addListener(listener) {
                const guarded = function (...args) {
                    try {
                        listener(...args);
                    } catch (error) {
                        result(false, error + "\n" + (error && error.stack));
                    }
                };
                wrapped.set(listener, guarded);
                heardFrom.addListener(guarded);
            },
            removeListener(listener) {
                heardFrom.removeListener(wrapped.get(listener));
                wrapped.delete(listener);
            },
            hasListener(listener) { return wrapped.has(listener); },
        },
    };
}
if (bridge.testing && !bridge.userScript)
    api.test = testApi();

// For whoever is finding out what an extension needs (SASHFOLD_EXT_TRACE,
// SASHFOLD_EXT_TIMELINE):
// the API seen through a watcher that tells of each name read and not
// there, once, with the kind of script that read it.
const shown = bridge.trace > 0 ? watched(api, "chrome", new Set_()) : api;
if (!bridge.alone) {
    ObjectDefineProperty(global, "chrome", { value: shown, writable: true, enumerable: false, configurable: true });
    ObjectDefineProperty(global, "browser", { value: shown, writable: true, enumerable: false, configurable: true });
}
})
