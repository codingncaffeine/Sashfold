// Each function sends something into the page in front and says in the
// console, on one line, what came of it.
const gecko = chrome.runtime.getURL("").startsWith("moz");
const api = gecko ? browser : chrome;
const nameOf = url => url.startsWith("about:") ? url : url.split("/").pop();
let tabId, frames;
async function look() {
  tabId = (await api.tabs.query({ active: true, currentWindow: true }))[0].id;
  frames = {};
  for (const one of await api.webNavigation.getAllFrames({ tabId }))
    frames[nameOf(one.url)] = one;
}
const tell = (name, value) => console.log(name + ":" + (typeof value === "string" ? value : JSON.stringify(value)));
const failure = promise => promise.then(value => "no error, but " + JSON.stringify(value), error => error.message);
const send = (target, func, more) => api.scripting.executeScript({ target: { tabId, ...target }, func, ...more });
const tabs = (method, details) => new Promise(done => chrome.tabs[method](tabId, details, value => done(chrome.runtime.lastError ? chrome.runtime.lastError.message : value)));
const ids = text => text.replace(/\b(tab|tab with id) \d+\b(?=\.?$)/, "$1 TAB").replace(/moz-extension:\/\/[^/]*/, "BASE");

const act = {
  // Every document answers, the page's own first, each by its frame and its document.
  async all() {
    const got = await send({ allFrames: true }, () => document.title || location.href);
    tell("all", got.map(one => one.result).join());
    tell("ids", got.every(one => Object.values(frames).some(f => f.frameId === one.frameId && f.documentId === one.documentId)));
  },
  async one() {
    const inner = frames["extension-send-inner.html"];
    const top = frames["extension-send.html"];
    const by = [await send({}, () => document.title), await send({ frameIds: [inner.frameId] }, () => document.title),
      await send({ documentIds: [inner.documentId] }, () => document.title), await send({ frameIds: [inner.frameId, 0, inner.frameId] }, () => document.title)];
    tell("one", by.map(got => got.map(one => one.result).sort().join("+")).join());
    tell("top", (await send({ documentIds: [top.documentId] }, () => document.title)).length);
  },
  // The value of a promise is waited for; a page's own world has one too;
  // what one script declares the next sees.
  async values() {
    const got = [await send({}, (a, b) => new Promise(done => setTimeout(done, 5, a + b)), { args: [2, 3] }),
      await send({}, () => typeof pageSecret + typeof chrome.runtime, { world: "MAIN" }), await send({}, () => typeof pageSecret + typeof chrome.runtime),
      await api.scripting.executeScript({ target: { tabId }, files: ["first.js", gecko ? "/second%20%232.js" : "/second #2.js"] }), await send({}, () => {})];
    tell("values", got.map(one => String(one[0].result)).join());
  },
  async kinds() {
    const got = await send({}, () => ({ node: document.body, when: new Date(0), list: [undefined, 1], none: undefined, map: new Map([[1, 2]]) }));
    const value = got[0].result;
    tell("kinds", value === undefined ? got[0].error.message.replace(/moz-extension:\/\/[^/]*/, "BASE") : Object.keys(value).join() + " " + JSON.stringify(value));
    const map = (await send({}, () => new Map([[1, 2]])))[0].result;
    tell("map", map instanceof Map ? "a map of " + map.size : JSON.stringify(map));
  },
  async thrown() {
    tell("thrown", (await failure(send({}, () => { throw new Error("from inside"); }).then(got => got[0].error ? "error " + got[0].error.message : "result " + got[0].result))));
    tell("old", await tabs("executeScript", { code: "throw new Error('from inside')" }));
  },
  // The older methods: values alone, one frame or it and those below.
  async older() {
    const url = "document.title || location.href";
    const inner = frames["extension-send-inner.html"].frameId;
    tell("older", [await tabs("executeScript", { code: url }), await tabs("executeScript", { code: url, frameId: inner }),
      await tabs("executeScript", { code: url, allFrames: true }), await tabs("executeScript", { code: url, allFrames: true, matchAboutBlank: true }),
      await tabs("executeScript", { file: "first.js" })].map(got => [].concat(got).join("+")).join());
  },
  // A sheet is no element of the page's, and is one it cannot see; the
  // user's wins over the page's own !important; it is taken off by what it
  // was put on as.
  async sheets() {
    const css = "#mark { color: rgb(1, 2, 3) !important; background-color: rgb(4, 5, 6) !important }";
    const read = async () => (await send({ allFrames: true }, () => getComputedStyle(document.getElementById("mark")).color + "/" + getComputedStyle(document.getElementById("mark")).backgroundColor))
      .map(one => one.result.replaceAll("rgb", "").replaceAll(" ", "")).join();
    const steps = [await read()];
    const target = { tabId };
    await api.scripting.insertCSS({ target, css });
    steps.push(await read(), (await send({}, () => document.styleSheets.length + document.querySelectorAll("style").length))[0].result);
    await api.scripting.removeCSS({ target, css: css + " " });
    await api.scripting.removeCSS({ target, css, origin: "USER" });
    steps.push(await read());
    await api.scripting.removeCSS({ target, css });
    steps.push(await read());
    await api.scripting.insertCSS({ target: { tabId, allFrames: true }, css, origin: "USER" });
    steps.push(await read());
    await api.scripting.removeCSS({ target: { tabId, allFrames: true }, css, origin: "USER" });
    steps.push(await read());
    await tabs("insertCSS", { file: "sheet.css" });
    steps.push(await read());
    await tabs("removeCSS", { file: "sheet.css" });
    steps.push(await read());
    tell("sheets", steps.join(" | "));
  },
  async wrong() {
    const func = () => 1;
    for (const [name, call] of Object.entries({
      tab: () => api.scripting.executeScript({ target: { tabId: 987654 }, func }), frame: () => send({ frameIds: [0, 9999] }, func),
      form: () => send({ documentIds: ["none"] }, func), both: () => send({ frameIds: [0], allFrames: true }, func),
      file: () => api.scripting.executeScript({ target: { tabId }, files: ["not-there.js"] }), twice: () => api.scripting.executeScript({ target: { tabId }, files: ["first.js", "/first.js"] }).then(got => "sent"),
      neither: () => api.scripting.insertCSS({ target: { tabId } }) }))
      tell(name, ids(await failure(call())).replace(/file:\S*\//, ""));
    tell("blank", String(await tabs("executeScript", { code: "1", frameId: frames["about:srcdoc"].frameId })).replace(/at origin.*?\. /, "at its origin. "));
    tell("empty", String(await tabs("executeScript", {})));
  },
};
// A page of the browser's own is nobody's to send anything into.
const refused = async () => tell("refused", ids(await failure(send({}, () => 1))) + " / " + await tabs("executeScript", { code: "1" }));
