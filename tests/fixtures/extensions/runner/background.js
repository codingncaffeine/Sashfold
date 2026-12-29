// The fixture's background: it notes how it came to be running, answers its
// pages' messages in each of the ways a listener may, and echoes on a port.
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
