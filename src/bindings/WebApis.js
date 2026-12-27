// Interfaces written in JS and run as the engine's own code, as Streams.js
// is (its head says how, and what `primordials` is for): the Prioritized
// Task Scheduling API — scheduler, TaskController, TaskSignal — and DOM's
// XPath — XPathEvaluator, XPathExpression, XPathResult, document.evaluate.
(function (global, primordials) {
"use strict";

const Promise_ = primordials.Promise;
const TypeError_ = primordials.TypeError;
const ReflectApply = primordials.ReflectApply;
const ObjectDefineProperty = primordials.ObjectDefineProperty;
const ObjectGetOwnPropertyNames = primordials.ObjectGetOwnPropertyNames;
const ObjectGetOwnPropertyDescriptor = primordials.ObjectGetOwnPropertyDescriptor;
const ObjectSetPrototypeOf = primordials.ObjectSetPrototypeOf;
const SymbolToStringTag = primordials.SymbolToStringTag;
const AbortController_ = primordials.AbortController;
const AbortSignal_ = primordials.AbortSignal;
const DOMException_ = primordials.DOMException;
const eventTargetAdd = primordials.eventTargetAdd;
const eventTargetDispatch = primordials.eventTargetDispatch;
const queueTask = primordials.queueTask;
const setTimeout_ = primordials.setTimeout;

function expose(constructor, name)
{
    const prototype = constructor.prototype;
    const keys = ObjectGetOwnPropertyNames(prototype);
    for (let i = 0; i < keys.length; i++) {
        if (keys[i] === "constructor")
            continue;
        const descriptor = ObjectGetOwnPropertyDescriptor(prototype, keys[i]);
        descriptor.enumerable = true;
        ObjectDefineProperty(prototype, keys[i], descriptor);
    }
    ObjectDefineProperty(prototype, SymbolToStringTag, { value: name, writable: false, enumerable: false, configurable: true });
    ObjectDefineProperty(global, name, { value: constructor, writable: true, enumerable: false, configurable: true });
}

const INTERNAL = {};
function internalOnly(token)
{
    if (token !== INTERNAL)
        throw new TypeError_("Illegal constructor");
}
const isObject = (value) => typeof value === "object" && value !== null || typeof value === "function";

// --- Prioritized Task Scheduling -----------------------------------------------------------

const priorities = ["user-blocking", "user-visible", "background"];
function priorityIndex(value, what)
{
    const text = `${value}`;
    for (let i = 0; i < priorities.length; i++) {
        if (priorities[i] === text)
            return i;
    }
    throw new TypeError_(`${what}: The provided value '${text}' is not a valid enum value of type TaskPriority.`);
}

// Two queues to a priority, what continues a task before what starts one:
// the first task of the first queue that has any runs next, one to a turn.
const queues = [[], [], [], [], [], []];
let asked = 0;
function enqueue(task, index)
{
    const queue = task.queue = queues[index * 2 + (task.continues ? 0 : 1)];
    // In the order they were asked for, wherever they waited before.
    task.order ??= asked++;
    let at = queue.length;
    for (; at > 0 && queue[at - 1].order > task.order; at--)
        queue[at] = queue[at - 1];
    queue[at] = task;
    queueTask(runNext);
}
function dequeue(task)
{
    const queue = task.queue;
    if (!queue)
        return;
    task.queue = undefined;
    for (let i = 0; i < queue.length; i++) {
        if (queue[i] === task) {
            for (; i + 1 < queue.length; i++)
                queue[i] = queue[i + 1];
            queue.length--;
            return;
        }
    }
}
function runNext()
{
    for (let i = 0; i < queues.length; i++) {
        if (queues[i].length > 0) {
            const task = queues[i][0];
            dequeue(task);
            task.run();
            return;
        }
    }
}

// A TaskSignal is an AbortSignal the engine made, given this interface's
// prototype and a place for its priority.
let signalSlots;
const Holder = function (object) { return object; };
class SignalStamp extends Holder {
    #s;
    static { signalSlots = (o) => (isObject(o) && #s in o) ? o.#s : undefined; }
    constructor(signal, priority) { super(signal); this.#s = { priority, tasks: [], changing: false, handler: null }; }
}

class TaskSignal extends AbortSignal_ {
    constructor(token) { internalOnly(token); }
    get priority() { return priorities[slotsOf(this).priority]; }
    get onprioritychange() { return slotsOf(this).handler; }
    set onprioritychange(value)
    {
        const slots = slotsOf(this);
        if (slots.handler === null && typeof value === "function")
            ReflectApply(eventTargetAdd, this, ["prioritychange", function (event) {
                if (typeof slots.handler === "function")
                    ReflectApply(slots.handler, this, [event]);
            }]);
        slots.handler = typeof value === "function" ? value : null;
    }
}
function slotsOf(signal)
{
    const slots = signalSlots(signal);
    if (!slots)
        throw new TypeError_("Illegal invocation");
    return slots;
}

class TaskPriorityChangeEvent extends primordials.Event {
    #previous;
    constructor(type, init)
    {
        if (!isObject(init) || init.previousPriority === undefined)
            throw new TypeError_("Failed to construct 'TaskPriorityChangeEvent': Failed to read the 'previousPriority' property from 'TaskPriorityChangeEventInit': Required member is undefined.");
        super(type, init);
        this.#previous = priorityIndex(init.previousPriority, "Failed to construct 'TaskPriorityChangeEvent'");
    }
    get previousPriority() { return priorities[this.#previous]; }
}

class TaskController extends AbortController_ {
    constructor(init = undefined)
    {
        super();
        const given = isObject(init) ? init.priority : undefined;
        const priority = given === undefined ? 1 : priorityIndex(given, "Failed to construct 'TaskController'");
        const signal = ReflectApply(primordials.abortControllerSignal, this, []);
        ObjectSetPrototypeOf(signal, TaskSignal.prototype);
        new SignalStamp(signal, priority);
    }
    setPriority(priority)
    {
        const signal = ReflectApply(primordials.abortControllerSignal, this, []);
        const slots = slotsOf(signal);
        const next = priorityIndex(priority, "Failed to execute 'setPriority' on 'TaskController'");
        if (slots.changing)
            throw new DOMException_("Failed to execute 'setPriority' on 'TaskController': Cannot change priority when a prioritychange event is in progress.", "NotAllowedError");
        if (next === slots.priority)
            return;
        const previous = slots.priority;
        slots.priority = next;
        for (let i = 0; i < slots.tasks.length; i++) {
            const task = slots.tasks[i];
            if (task.queue) {
                dequeue(task);
                enqueue(task, next);
            }
        }
        slots.changing = true;
        try {
            ReflectApply(eventTargetDispatch, signal, [new TaskPriorityChangeEvent("prioritychange", { previousPriority: priorities[previous] })]);
        } finally {
            slots.changing = false;
        }
    }
}

function forget(slots, task)
{
    if (!slots)
        return;
    let kept = 0;
    for (let i = 0; i < slots.tasks.length; i++) {
        if (slots.tasks[i] !== task)
            slots.tasks[kept++] = slots.tasks[i];
    }
    slots.tasks.length = kept;
}

// What a task's callback runs under, which a yield() in it goes on with.
let running = { signal: undefined, priority: undefined };

class Scheduler {
    constructor(token) { internalOnly(token); }
    postTask(callback, options = undefined)
    {
        return new Promise_((resolve, reject) => {
            if (typeof callback !== "function")
                throw new TypeError_("Failed to execute 'postTask' on 'Scheduler': parameter 1 is not of type 'Function'.");
            const given = isObject(options) ? options : {};
            const delay = given.delay === undefined ? 0 : +given.delay;
            if (!(delay >= 0 && delay < 1e15))
                throw new TypeError_("Failed to execute 'postTask' on 'Scheduler': Failed to read the 'delay' property from 'SchedulerPostTaskOptions': Value is outside the 'unsigned long long' value range.");
            const fixed = given.priority === undefined ? undefined : priorityIndex(given.priority, "Failed to execute 'postTask' on 'Scheduler'");
            const signal = given.signal;
            if (signal !== undefined && !(signal instanceof AbortSignal_))
                throw new TypeError_("Failed to execute 'postTask' on 'Scheduler': Failed to read the 'signal' property from 'SchedulerPostTaskOptions': Failed to convert value to 'AbortSignal'.");
            if (signal && signal.aborted)
                throw signal.reason;
            const slots = fixed === undefined ? signalSlots(signal) : undefined;
            const task = { continues: false, queue: undefined, over: false, run: undefined };
            task.run = () => {
                task.over = true;
                forget(slots, task);
                const outer = running;
                running = { signal, priority: fixed };
                try {
                    resolve(callback());
                } catch (error) {
                    reject(error);
                } finally {
                    running = outer;
                    task.settled = true;
                }
            };
            if (signal)
                ReflectApply(eventTargetAdd, signal, ["abort", () => {
                    if (task.settled)
                        return;
                    task.over = true;
                    dequeue(task);
                    forget(slots, task);
                    reject(signal.reason);
                }, { once: true }]);
            if (slots)
                slots.tasks[slots.tasks.length] = task;
            const start = () => {
                if (!task.over)
                    enqueue(task, fixed ?? (slots ? slots.priority : 1));
            };
            if (delay > 0)
                ReflectApply(setTimeout_, global, [start, delay]);
            else
                start();
        });
    }
    yield()
    {
        const from = running;
        return new Promise_((resolve, reject) => {
            if (from.signal && from.signal.aborted)
                throw from.signal.reason;
            const slots = from.priority === undefined ? signalSlots(from.signal) : undefined;
            const task = { continues: true, queue: undefined, over: false, run: () => resolve(undefined) };
            if (from.signal)
                ReflectApply(eventTargetAdd, from.signal, ["abort", () => { dequeue(task); reject(from.signal.reason); }, { once: true }]);
            enqueue(task, from.priority ?? (slots ? slots.priority : 1));
        });
    }
}

if (AbortController_ && queueTask) {
    expose(Scheduler, "Scheduler");
    expose(TaskSignal, "TaskSignal");
    expose(TaskController, "TaskController");
    expose(TaskPriorityChangeEvent, "TaskPriorityChangeEvent");
}
const scheduler = AbortController_ && queueTask ? new Scheduler(INTERNAL) : undefined;

// --- XPath 1.0 ------------------------------------------------------------------------------

const Document_ = primordials.DocumentPrototype;
if (!Document_)
    return scheduler;

const resolveNamespace = primordials.resolveNamespace;
const documentVersion = primordials.documentVersion;

const syntaxError = (text) => new DOMException_(`Failed to execute 'evaluate' on 'Document': The string '${text}' is not a valid XPath expression.`, "SyntaxError");

const tokenPattern = /[ \t\r\n]*(?:(\d+(?:\.\d*)?|\.\d+)|("[^"]*"|'[^']*')|(\.\.|::|\/\/|<=|>=|!=|[()[\].@,|+\-=<>\/*$])|([\p{L}_][\p{L}\p{N}_.\-·]*(?::(?!:)(?:\*|[\p{L}_][\p{L}\p{N}_.\-·]*))?))/uy;
const axes = { __proto__: null, "ancestor": 1, "ancestor-or-self": 1, "attribute": 1, "child": 1, "descendant": 1, "descendant-or-self": 1, "following": 1, "following-sibling": 1, "namespace": 1, "parent": 1, "preceding": 1, "preceding-sibling": 1, "self": 1 };
const reverseAxes = { __proto__: null, "ancestor": 1, "ancestor-or-self": 1, "preceding": 1, "preceding-sibling": 1 };
const nodeTypes = { __proto__: null, "comment": 1, "text": 1, "processing-instruction": 1, "node": 1 };

function tokenize(text)
{
    const tokens = [];
    tokenPattern.lastIndex = 0;
    let at = 0;
    while (at < text.length) {
        tokenPattern.lastIndex = at;
        const match = tokenPattern.exec(text);
        if (!match) {
            if (/^[ \t\r\n]*$/.test(text.slice(at)))
                break;
            throw syntaxError(text);
        }
        at = tokenPattern.lastIndex;
        if (match[1] !== undefined)
            tokens.push({ kind: "number", value: +match[1] });
        else if (match[2] !== undefined)
            tokens.push({ kind: "string", value: match[2].slice(1, -1) });
        else {
            // A name after an operand is an operator; so is a `*` there (§3.7).
            const last = tokens[tokens.length - 1];
            const operand = last && !(last.kind === "operator" || (last.kind === "symbol" && last.value !== ")" && last.value !== "]" && last.value !== "." && last.value !== ".." && last.value !== "*"));
            const value = match[3] ?? match[4];
            const operator = operand && (value === "*" || value === "and" || value === "or" || value === "div" || value === "mod");
            tokens.push({ kind: operator ? "operator" : match[3] !== undefined ? "symbol" : "name", value });
        }
    }
    return tokens;
}

function parse(text, resolver)
{
    const tokens = tokenize(text);
    let at = 0;
    const peek = (value, ahead = 0) => { const t = tokens[at + ahead]; return t !== undefined && t.kind !== "string" && t.kind !== "number" && t.value === value; };
    const fail = () => { throw syntaxError(text); };
    const take = (value) => { if (!peek(value)) return false; at++; return true; };
    const expect = (value) => { if (!take(value)) fail(); };
    const isOperator = (value) => tokens[at] !== undefined && (tokens[at].kind === "operator" || tokens[at].kind === "symbol") && tokens[at].value === value;
    const namespaceOf = (prefix) => {
        const uri = resolveNamespace(resolver, prefix);
        if (uri === null)
            throw new DOMException_(`Failed to execute 'evaluate' on 'Document': The string '${text}' contains unresolvable namespaces.`, "NamespaceError");
        return uri || null; // the empty one is none
    };
    const binary = (next, operators) => () => {
        let left = next();
        for (;;) {
            let found;
            for (const operator of operators)
                if (isOperator(operator))
                    found = operator;
            if (found === undefined)
                return left;
            at++;
            left = { op: found, left, right: next() };
        }
    };
    const unary = () => {
        let negative = false;
        let any = false;
        while (isOperator("-")) { at++; negative = !negative; any = true; }
        const value = union();
        return any ? { op: "negate", value, negative } : value;
    };
    const multiplicative = binary(unary, ["*", "div", "mod"]);
    const additive = binary(multiplicative, ["+", "-"]);
    const relational = binary(additive, ["<", ">", "<=", ">="]);
    const equality = binary(relational, ["=", "!="]);
    const conjunction = binary(equality, ["and"]);
    const expression = binary(conjunction, ["or"]);
    function union()
    {
        let left = path();
        while (take("|"))
            left = { op: "|", left, right: path() };
        return left;
    }
    function predicates()
    {
        const list = [];
        while (take("[")) {
            list.push(expression());
            expect("]");
        }
        return list;
    }
    const everything = { axis: "descendant-or-self", test: { type: "node" }, predicates: [] };
    // `//name` is every descendant of the name, as long as no predicate
    // counts places among one parent's children: one walk, already in order.
    const under = (next) => {
        if (next.axis !== "child" || next.predicates.some((p) => countsPlaces(p)))
            return [everything, next];
        return [{ axis: "descendant", test: next.test, predicates: next.predicates }];
    };
    function path()
    {
        const token = tokens[at];
        if (token === undefined)
            fail();
        const call = token.kind === "name" && peek("(", 1) && !(token.value in nodeTypes);
        if (token.kind === "number" || token.kind === "string" || call || peek("(") || peek("$")) {
            const primary = { op: "filter", value: primaryExpression(), predicates: predicates() };
            if (!peek("/") && !peek("//"))
                return primary.predicates.length ? primary : primary.value;
            const steps = [];
            const deep = take("//");
            if (!deep)
                expect("/");
            relative(steps, deep);
            return { op: "path", from: primary, steps };
        }
        const steps = [];
        if (take("//")) {
            relative(steps, true);
            return { op: "path", absolute: true, steps };
        }
        if (take("/")) {
            const next = tokens[at];
            if (next && (next.kind === "name" || (next.kind === "symbol" && (next.value === "." || next.value === ".." || next.value === "@" || next.value === "*"))))
                relative(steps);
            return { op: "path", absolute: true, steps };
        }
        relative(steps);
        return { op: "path", steps };
    }
    function relative(steps, deep = false)
    {
        for (;;) {
            if (deep)
                steps.push(...under(step()));
            else
                steps.push(step());
            deep = take("//");
            if (!deep && !take("/"))
                return;
        }
    }
    function step()
    {
        if (take("."))
            return { axis: "self", test: { type: "node" }, predicates: [] };
        if (take(".."))
            return { axis: "parent", test: { type: "node" }, predicates: [] };
        let axis = "child";
        if (take("@")) {
            axis = "attribute";
        } else if (peek("::", 1)) {
            axis = tokens[at].value;
            if (!(axis in axes))
                fail();
            at += 2;
        }
        const token = tokens[at];
        if (token === undefined)
            fail();
        let test;
        if (take("*")) {
            test = { any: true };
        } else if (token.kind !== "name") {
            fail();
        } else {
            at++;
            if (token.value in nodeTypes && take("(")) {
                test = { type: token.value };
                if (token.value === "processing-instruction" && tokens[at] && tokens[at].kind === "string")
                    test.target = tokens[at++].value;
                expect(")");
            } else {
                const colon = token.value.indexOf(":");
                if (colon < 0)
                    test = { name: token.value, lower: asciiLower(token.value), namespace: null };
                else if (token.value.slice(colon + 1) === "*")
                    test = { any: true, namespace: namespaceOf(token.value.slice(0, colon)) };
                else
                    test = { name: token.value.slice(colon + 1), namespace: namespaceOf(token.value.slice(0, colon)) };
            }
        }
        return { axis, test, predicates: predicates() };
    }
    function primaryExpression()
    {
        if (take("(")) {
            const inner = expression();
            expect(")");
            return inner;
        }
        const token = tokens[at++];
        if (token.kind === "number" || token.kind === "string")
            return { op: "literal", value: token.value };
        if (token.kind !== "name")
            fail(); // variables: DOM's XPath has none to give
        expect("(");
        const parameters = [];
        if (!take(")")) {
            do
                parameters.push(expression());
            while (take(","));
            expect(")");
        }
        const known = functions[token.value];
        if (!known || parameters.length < known[0] || parameters.length > known[1])
            fail();
        return { op: "call", name: token.value, call: known[2], parameters };
    }
    const whole = expression();
    if (at !== tokens.length)
        fail();
    return whole;
}

// The parsers lowercase A to Z in an HTML name and nothing else.
const asciiLower = (text) => text.replace(/[A-Z]+/g, (letters) => letters.toLowerCase());

// Whether a predicate's answer can depend on the context position or size: it
// asks for one, or is a number, which is compared with the position.
const numeric = { __proto__: null, "last": 1, "position": 1, "count": 1, "string-length": 1, "number": 1, "sum": 1, "floor": 1, "ceiling": 1, "round": 1 };
const arithmetic = { __proto__: null, "+": 1, "-": 1, "*": 1, "div": 1, "mod": 1, "negate": 1 };
function asksPlace(e)
{
    switch (e.op) {
    case "literal": return false;
    case "call": return e.name === "position" || e.name === "last" || e.parameters.some((p) => asksPlace(p));
    case "negate": case "filter": return asksPlace(e.value);
    case "path": return e.from !== undefined && asksPlace(e.from);
    default: return asksPlace(e.left) || asksPlace(e.right);
    }
}
function countsPlaces(e)
{
    const isNumber = e.op === "literal" ? typeof e.value === "number" : e.op === "call" ? e.name in numeric : e.op in arithmetic;
    return isNumber || asksPlace(e);
}

// A node-set is an array in document order with no node twice.
const isSet = (value) => typeof value === "object";
function stringOf(node)
{
    switch (node.nodeType) {
    case 9: {
        const root = node.documentElement;
        return root ? root.textContent : "";
    }
    case 1: case 11: return node.textContent;
    case 2: return node.value;
    default: return node.nodeValue ?? "";
    }
}
function toText(value)
{
    if (isSet(value))
        return value.length ? stringOf(value[0]) : "";
    if (typeof value !== "number")
        return `${value}`;
    if (value === 0)
        return "0";
    const text = `${value}`;
    return text.includes("e") ? value.toLocaleString("en-US", { useGrouping: false, maximumFractionDigits: 20 }) : text;
}
function toNumber(value)
{
    if (typeof value === "number")
        return value;
    if (typeof value === "boolean")
        return value ? 1 : 0;
    const text = toText(value);
    return /^[ \t\r\n]*-?(?:\d+(?:\.\d*)?|\.\d+)[ \t\r\n]*$/.test(text) ? +text : NaN;
}
function toBoolean(value)
{
    return isSet(value) ? value.length > 0 : !!value;
}

function inOrder(nodes)
{
    if (nodes.length < 2)
        return nodes;
    const unique = [...new Set(nodes)];
    // An attribute comes after its element and before the element's children.
    const elementOf = (node) => node.nodeType === 2 ? node.ownerElement : node;
    return unique.sort((a, b) => {
        const from = elementOf(a);
        const to = elementOf(b);
        if (from === to) {
            if (a === from || b === to)
                return a === from ? -1 : 1;
            for (const attribute of from.attributes)
                if (attribute === a || attribute === b)
                    return attribute === a ? -1 : 1;
            return 0;
        }
        const where = from.compareDocumentPosition(to);
        return where & 4 ? -1 : where & 2 ? 1 : 0;
    });
}
function merged(a, b)
{
    return inOrder(a.concat(b));
}

const documentOf = (node) => node.nodeType === 9 ? node : node.nodeType === 2 ? node.ownerElement?.ownerDocument : node.ownerDocument;
const parentOf = (node) => node.nodeType === 2 ? node.ownerElement : node.parentNode;
function* along(axis, node)
{
    switch (axis) {
    case "self": yield node; return;
    case "child":
        if (node.nodeType !== 2)
            for (let n = node.firstChild; n; n = n.nextSibling)
                yield n;
        return;
    case "descendant-or-self": yield node; // and on
    case "descendant": {
        if (node.nodeType === 2)
            return;
        let n = node.firstChild;
        while (n) {
            yield n;
            if (n.firstChild) {
                n = n.firstChild;
                continue;
            }
            while (n && n !== node && !n.nextSibling)
                n = n.parentNode;
            n = !n || n === node ? null : n.nextSibling;
        }
        return;
    }
    case "parent": {
        const parent = parentOf(node);
        if (parent)
            yield parent;
        return;
    }
    case "ancestor-or-self": yield node; // and on
    case "ancestor":
        for (let n = parentOf(node); n; n = n.parentNode)
            yield n;
        return;
    case "following-sibling":
        if (node.nodeType !== 2)
            for (let n = node.nextSibling; n; n = n.nextSibling)
                yield n;
        return;
    case "preceding-sibling":
        if (node.nodeType !== 2)
            for (let n = node.previousSibling; n; n = n.previousSibling)
                yield n;
        return;
    case "following": {
        let from = node;
        if (node.nodeType === 2) {
            from = node.ownerElement;
            if (!from)
                return;
            yield* along("descendant", from);
        }
        for (let n = from; n; n = n.parentNode)
            for (let s = n.nextSibling; s; s = s.nextSibling)
                yield* along("descendant-or-self", s);
        return;
    }
    case "preceding":
        for (let n = node.nodeType === 2 ? node.ownerElement : node; n; n = n.parentNode)
            for (let s = n.previousSibling; s; s = s.previousSibling) {
                const under = [...along("descendant-or-self", s)];
                for (let i = under.length; i-- > 0;)
                    yield under[i];
            }
        return;
    case "attribute":
        if (node.nodeType === 1)
            for (const attribute of node.attributes)
                if (attribute.namespaceURI !== "http://www.w3.org/2000/xmlns/")
                    yield attribute;
        return;
    }
}

const html = "http://www.w3.org/1999/xhtml";
function passes(node, test, axis)
{
    const type = node.nodeType;
    if (test.type !== undefined) {
        switch (test.type) {
        case "node": return true;
        case "text": return type === 3 || type === 4;
        case "comment": return type === 8;
        default: return type === 7 && (test.target === undefined || node.target === test.target);
        }
    }
    if (type !== (axis === "attribute" ? 2 : 1))
        return false;
    if (test.any)
        return test.namespace === undefined || node.namespaceURI === test.namespace;
    if (test.namespace !== null)
        return node.localName === test.name && node.namespaceURI === test.namespace;
    // An HTML document's names are matched whatever their case, and an
    // unprefixed one finds an HTML element (DOM's XPath, as engines have it).
    const owner = type === 2 ? node.ownerElement : node;
    if (owner && owner.namespaceURI === html && owner.ownerDocument.contentType === "text/html")
        return node.localName === test.lower && (type === 1 || node.namespaceURI === null);
    return node.localName === test.name && node.namespaceURI === null;
}

function filtered(nodes, predicate)
{
    const kept = [];
    for (let i = 0; i < nodes.length; i++) {
        const value = run(predicate, { node: nodes[i], position: i + 1, size: nodes.length });
        if (typeof value === "number" ? value === i + 1 : toBoolean(value))
            kept.push(nodes[i]);
    }
    return kept;
}

const compare = {
    __proto__: null,
    "=": (a, b) => a === b, "!=": (a, b) => a !== b,
    "<": (a, b) => a < b, ">": (a, b) => a > b, "<=": (a, b) => a <= b, ">=": (a, b) => a >= b,
};
function compared(op, left, right)
{
    const test = compare[op];
    const equality = op === "=" || op === "!=";
    if (isSet(left) && isSet(right)) {
        const others = right.map(stringOf);
        return left.some((node) => {
            const text = stringOf(node);
            return others.some((other) => equality ? test(text, other) : test(toNumber(text), toNumber(other)));
        });
    }
    if (isSet(left) || isSet(right)) {
        const [set, other, flipped] = isSet(left) ? [left, right, false] : [right, left, true];
        if (typeof other === "boolean") {
            const a = toBoolean(set);
            return equality ? test(a, other) : flipped ? test(+other, +a) : test(+a, +other);
        }
        return set.some((node) => {
            const text = stringOf(node);
            if (equality)
                return typeof other === "number" ? test(toNumber(text), other) : test(text, other);
            return flipped ? test(toNumber(other), toNumber(text)) : test(toNumber(text), toNumber(other));
        });
    }
    if (!equality)
        return test(toNumber(left), toNumber(right));
    if (typeof left === "boolean" || typeof right === "boolean")
        return test(toBoolean(left), toBoolean(right));
    if (typeof left === "number" || typeof right === "number")
        return test(toNumber(left), toNumber(right));
    return test(left, right);
}

function run(expression, context)
{
    switch (expression.op) {
    case "literal": return expression.value;
    case "call": return expression.call(context, ...expression.parameters.map((parameter) => run(parameter, context)));
    case "or": return toBoolean(run(expression.left, context)) || toBoolean(run(expression.right, context));
    case "and": return toBoolean(run(expression.left, context)) && toBoolean(run(expression.right, context));
    case "+": return toNumber(run(expression.left, context)) + toNumber(run(expression.right, context));
    case "-": return toNumber(run(expression.left, context)) - toNumber(run(expression.right, context));
    case "*": return toNumber(run(expression.left, context)) * toNumber(run(expression.right, context));
    case "div": return toNumber(run(expression.left, context)) / toNumber(run(expression.right, context));
    case "mod": return toNumber(run(expression.left, context)) % toNumber(run(expression.right, context));
    case "negate": {
        const value = toNumber(run(expression.value, context));
        return expression.negative ? -value : value;
    }
    case "|": return merged(asSet(run(expression.left, context)), asSet(run(expression.right, context)));
    case "filter": {
        let value = run(expression.value, context);
        for (const predicate of expression.predicates)
            value = filtered(asSet(value), predicate);
        return value;
    }
    case "path": {
        let nodes;
        if (expression.from) {
            nodes = asSet(run(expression.from, context));
        } else if (expression.absolute) {
            let root = context.node;
            for (let parent = parentOf(root); parent; parent = parentOf(root))
                root = parent;
            nodes = [root];
        } else {
            nodes = [context.node];
        }
        for (const step of expression.steps) {
            const found = [];
            for (const node of nodes) {
                let reached = [];
                for (const candidate of along(step.axis, node))
                    if (passes(candidate, step.test, step.axis))
                        reached.push(candidate);
                for (const predicate of step.predicates)
                    reached = filtered(reached, predicate);
                for (const one of reached)
                    found.push(one);
            }
            nodes = nodes.length > 1 || step.axis in reverseAxes ? inOrder(found) : found;
        }
        return nodes;
    }
    default: return compared(expression.op, run(expression.left, context), run(expression.right, context));
    }
}
function asSet(value)
{
    if (!isSet(value))
        throw new DOMException_("The expression is not a node-set.", "SyntaxError");
    return value;
}

const given = (context, value) => value === undefined ? [context.node] : value;
const functions = {
    __proto__: null,
    "last": [0, 0, (context) => context.size],
    "position": [0, 0, (context) => context.position],
    "count": [1, 1, (context, set) => asSet(set).length],
    "id": [1, 1, (context, value) => {
        const owner = documentOf(context.node);
        if (!owner)
            return [];
        const texts = isSet(value) ? value.map(stringOf) : [toText(value)];
        const found = [];
        for (const text of texts)
            for (const id of text.split(/[ \t\r\n]+/)) {
                const element = id && owner.getElementById(id);
                if (element)
                    found.push(element);
            }
        return inOrder(found);
    }],
    "local-name": [0, 1, (context, set) => { const node = asSet(given(context, set))[0]; return node ? node.localName ?? node.target ?? "" : ""; }],
    "namespace-uri": [0, 1, (context, set) => { const node = asSet(given(context, set))[0]; return node ? node.namespaceURI ?? "" : ""; }],
    "name": [0, 1, (context, set) => { const node = asSet(given(context, set))[0]; return node && (node.nodeType === 1 || node.nodeType === 2 || node.nodeType === 7) ? node.nodeName : ""; }],
    "string": [0, 1, (context, value) => toText(given(context, value))],
    "concat": [2, Infinity, (context, ...values) => values.map(toText).join("")],
    "starts-with": [2, 2, (context, a, b) => toText(a).startsWith(toText(b))],
    "contains": [2, 2, (context, a, b) => toText(a).includes(toText(b))],
    "substring-before": [2, 2, (context, a, b) => { const text = toText(a); const at = text.indexOf(toText(b)); return at < 0 ? "" : text.slice(0, at); }],
    "substring-after": [2, 2, (context, a, b) => { const text = toText(a); const mark = toText(b); const at = text.indexOf(mark); return at < 0 ? "" : text.slice(at + mark.length); }],
    "substring": [2, 3, (context, value, from, count) => {
        const start = Math.round(toNumber(from));
        const end = count === undefined ? Infinity : start + Math.round(toNumber(count));
        let out = "";
        let position = 0;
        for (const character of toText(value)) {
            position++;
            if (position >= start && position < end)
                out += character;
        }
        return out;
    }],
    "string-length": [0, 1, (context, value) => [...toText(given(context, value))].length],
    "normalize-space": [0, 1, (context, value) => toText(given(context, value)).replace(/[ \t\r\n]+/g, " ").replace(/^ | $/g, "")],
    "translate": [3, 3, (context, value, from, to) => {
        const before = [...toText(from)];
        const after = [...toText(to)];
        let out = "";
        for (const character of toText(value)) {
            const at = before.indexOf(character);
            out += at < 0 ? character : after[at] ?? "";
        }
        return out;
    }],
    "boolean": [1, 1, (context, value) => toBoolean(value)],
    "not": [1, 1, (context, value) => !toBoolean(value)],
    "true": [0, 0, () => true],
    "false": [0, 0, () => false],
    "lang": [1, 1, (context, value) => {
        const wanted = asciiLower(toText(value));
        for (let node = context.node; node; node = parentOf(node)) {
            if (node.nodeType !== 1)
                continue;
            const language = node.getAttribute("xml:lang") ?? node.getAttribute("lang");
            if (language !== null)
                return asciiLower(language) === wanted || asciiLower(language).startsWith(wanted + "-");
        }
        return false;
    }],
    "number": [0, 1, (context, value) => toNumber(given(context, value))],
    "sum": [1, 1, (context, set) => { let total = 0; for (const node of asSet(set)) total += toNumber(stringOf(node)); return total; }],
    "floor": [1, 1, (context, value) => Math.floor(toNumber(value))],
    "ceiling": [1, 1, (context, value) => Math.ceil(toNumber(value))],
    "round": [1, 1, (context, value) => Math.round(toNumber(value))],
};

const resultTypes = ["ANY_TYPE", "NUMBER_TYPE", "STRING_TYPE", "BOOLEAN_TYPE", "UNORDERED_NODE_ITERATOR_TYPE", "ORDERED_NODE_ITERATOR_TYPE",
    "UNORDERED_NODE_SNAPSHOT_TYPE", "ORDERED_NODE_SNAPSHOT_TYPE", "ANY_UNORDERED_NODE_TYPE", "FIRST_ORDERED_NODE_TYPE"];

class XPathResult {
    #type;
    #value;
    #next = 0;
    #document = null;
    #version = 0;
    constructor(token, type, value, node)
    {
        internalOnly(token);
        if (type === 0)
            type = typeof value === "number" ? 1 : typeof value === "string" ? 2 : typeof value === "boolean" ? 3 : 4;
        if (type > 3 && !isSet(value))
            throw new TypeError_("Failed to execute 'evaluate' on 'Document': The result is not a node set, and therefore cannot be converted to the desired type.");
        this.#type = type;
        this.#value = type === 1 ? toNumber(value) : type === 2 ? toText(value) : type === 3 ? toBoolean(value) : value;
        if (type === 4 || type === 5) {
            this.#document = documentOf(node) ?? null;
            this.#version = documentVersion(this.#document);
        }
    }
    #as(wanted, name)
    {
        if (!wanted)
            throw new TypeError_(`Failed to read the '${name}' property from 'XPathResult': The result type is not one that has it.`);
        return this.#value;
    }
    get resultType() { return this.#type; }
    get numberValue() { return this.#as(this.#type === 1, "numberValue"); }
    get stringValue() { return this.#as(this.#type === 2, "stringValue"); }
    get booleanValue() { return this.#as(this.#type === 3, "booleanValue"); }
    get singleNodeValue() { return this.#as(this.#type === 8 || this.#type === 9, "singleNodeValue")[0] ?? null; }
    // An iterator is good until its document changes (DOM 3 XPath §1.4).
    get invalidIteratorState() { return this.#document !== null && documentVersion(this.#document) !== this.#version; }
    get snapshotLength() { return this.#as(this.#type === 6 || this.#type === 7, "snapshotLength").length; }
    iterateNext()
    {
        const nodes = this.#as(this.#type === 4 || this.#type === 5, "iterateNext");
        if (this.invalidIteratorState)
            throw new DOMException_("Failed to execute 'iterateNext' on 'XPathResult': The document has mutated since the result was returned.", "InvalidStateError");
        return nodes[this.#next++] ?? null;
    }
    snapshotItem(index) { return this.#as(this.#type === 6 || this.#type === 7, "snapshotItem")[index >>> 0] ?? null; }
}

function evaluated(expression, node, type)
{
    if (!isObject(node) || typeof node.nodeType !== "number")
        throw new TypeError_("Failed to execute 'evaluate': parameter 2 is not of type 'Node'.");
    type = (type ?? 0) & 0xFFFF;
    if (type > 9)
        throw new DOMException_(`The result type ${type} is not one of XPathResult's.`, "NotSupportedError");
    return new XPathResult(INTERNAL, type, run(expression, { node, position: 1, size: 1 }), node);
}

class XPathExpression {
    #parsed;
    constructor(token, parsed) { internalOnly(token); this.#parsed = parsed; }
    evaluate(contextNode, type = 0, result = null) { return evaluated(this.#parsed, contextNode, type); }
}

function operations(target, enumerable)
{
    const define = (name, value) => ObjectDefineProperty(target, name, { value, writable: true, enumerable, configurable: true });
    define("evaluate", { evaluate(expression, contextNode, resolver = null, type = 0, result = null) { return evaluated(parse(`${expression}`, resolver), contextNode, type); } }.evaluate);
    define("createExpression", { createExpression(expression, resolver = null) { return new XPathExpression(INTERNAL, parse(`${expression}`, resolver)); } }.createExpression);
    define("createNSResolver", { createNSResolver(nodeResolver) { return nodeResolver; } }.createNSResolver);
}

class XPathEvaluator {}
operations(XPathEvaluator.prototype, true);
expose(XPathEvaluator, "XPathEvaluator");
expose(XPathExpression, "XPathExpression");
expose(XPathResult, "XPathResult");
for (let i = 0; i < resultTypes.length; i++) {
    const constant = { value: i, writable: false, enumerable: true, configurable: false };
    ObjectDefineProperty(XPathResult, resultTypes[i], constant);
    ObjectDefineProperty(XPathResult.prototype, resultTypes[i], constant);
}
operations(Document_, true);
return scheduler; // what the window's attribute answers
})
