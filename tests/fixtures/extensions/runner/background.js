// The fixture's background: it notes how it came to be running, answers its
// pages' messages in each of the ways a listener may, and echoes on a port.
// It is a service worker: what it imports has run by the next line, and it
// hears that it was installed and activated.
const workerEvents = [];
self.addEventListener("install", function (event) { workerEvents.push("install:" + typeof event.waitUntil); });
self.addEventListener("activate", function () { workerEvents.push("activate"); });
importScripts("lib/imported.js", "/lib/second.js");
let importFailure = "none";
try {
    importScripts("lib/missing.js");
} catch (error) {
    importFailure = error.message;
}
chrome.runtime.onInstalled.addListener(function (details) {
    chrome.storage.local.set({ installed: details.reason });
});
chrome.runtime.onStartup.addListener(function () {
    chrome.storage.local.set({ started: true });
});
chrome.runtime.onMessage.addListener(function (message, sender, sendResponse) {
    if (message.kind === "echo") {
        sendResponse({ echo: message.text, from: sender.url, tab: typeof (sender.tab && sender.tab.id), id: sender.id === chrome.runtime.id });
    } else if (message.kind === "later") {
        setTimeout(function () { sendResponse("after a while"); }, 10);
        return true;
    } else if (message.kind === "promise") {
        return Promise.resolve("promised");
    } else if (message.kind === "ask-back") {
        // Asked by its script in a page: it asks that script in turn, and
        // passes on what it is told.
        chrome.tabs.sendMessage(sender.tab.id, { kind: "title" }).then(function (answer) { sendResponse(answer); });
        return true;
    } else if (message.kind === "events") {
        sendResponse(seen.splice(0));
    } else if (message.kind === "imports") {
        sendResponse({ first: importedFirst, second: importedSecond(), failure: importFailure, worker: workerEvents.join(","), skip: typeof skipWaiting });
    } else if (message.kind === "where") {
        sendResponse({ background: typeof document, url: location.pathname });
    }
    // Anything else: heard, and not answered.
    return undefined;
});
chrome.runtime.onConnect.addListener(function (port) {
    port.onMessage.addListener(function (message) {
        if (message === "bye")
            port.disconnect();
        else
            port.postMessage({ got: message, name: port.name });
    });
});

// What it hears of the tabs, kept until a page asks for it.
const seen = [];
chrome.tabs.onCreated.addListener(function (tab) { seen.push("created:" + typeof tab.id + ":" + tab.active); });
chrome.tabs.onUpdated.addListener(function (id, change, tab) {
    if (change.status === "complete")
        seen.push("complete:" + tab.url);
});
chrome.tabs.onActivated.addListener(function (info) { seen.push("activated:" + typeof info.tabId); });
chrome.tabs.onRemoved.addListener(function (id, info) { seen.push("removed:" + info.isWindowClosing); });
chrome.action.onClicked.addListener(function (tab) { seen.push("pressed:" + tab.title); });
chrome.commands.onCommand.addListener(function (name, tab) { seen.push("command:" + name + ":" + tab.title); });
