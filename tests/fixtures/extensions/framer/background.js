// Keeps what the frames' scripts say, each with the frame it came from, and
// asks one frame back when told to.
const heard = [];
const written = [];
// The steps of a tab's own navigations, as they were told.
const navigated = [];
for (const name of ["onBeforeNavigate", "onCommitted", "onDOMContentLoaded", "onCompleted"]) {
    chrome.webNavigation[name].addListener(function (details) {
        navigated.push(name + ":" + details.url.replace(/^.*\//, "") + ":" + details.frameId + ":" + (details.tabId > 0));
    });
}
chrome.runtime.onMessage.addListener(function (message, sender, sendResponse) {
    if (message.kind === "here") {
        heard.push(Object.assign({ frame: sender.frameId, tab: sender.tab.id, url: sender.url.replace(/^.*\//, "") }, message.about));
        sendResponse(sender.frameId);
    } else if (message.kind === "written") {
        written.push(message.where + ":" + (sender.frameId > 0));
    } else if (message.kind === "heard") {
        sendResponse({ heard: heard.slice().sort((a, b) => (a.name + a.frame).localeCompare(b.name + b.frame)), written: written.slice().sort(), navigated });
    } else if (message.kind === "ask") {
        // One frame alone, by its number; then every frame of the tab.
        const inner = heard.find(entry => entry.name === "inner");
        chrome.tabs.sendMessage(sender.tab.id, { kind: "who" }, { frameId: inner.frame }).then(function (one) {
            return chrome.tabs.sendMessage(sender.tab.id, { kind: "who" }).then(function (first) {
                sendResponse({ one, first, topFrame: sender.frameId });
            });
        });
        return true;
    }
    return undefined;
});
