// What the panel's page said is kept, and so is what the browser said of
// the panel: opened, closed.
var heard = [];
chrome.sidePanel.onOpened.addListener(function (info) { heard.push("opened " + info.path); });
chrome.sidePanel.onClosed.addListener(function (info) { heard.push("closed " + info.path); });
// Pressed while it has no panel to open (the panel was turned off), the
// button is the extension's: the panel is turned on again, with its first page.
// Asked to (`open on press`), it opens the panel itself from the press it
// hears of, which the browser allows only in answer to a reader's act.
var opens = false;
chrome.action.onClicked.addListener(function () {
    heard.push("pressed");
    if (opens) {
        chrome.sidePanel.open({}).then(
            function () { heard.push("opened by the press"); },
            function (error) { heard.push("not opened: " + error.message); });
        return;
    }
    chrome.sidePanel.setOptions({ enabled: true, path: "panel.html" });
});
chrome.runtime.onMessage.addListener(function (message, sender, reply) {
    if (message && typeof message.note === "string") {
        chrome.storage.local.set({ note: message.note }).then(function () { reply({ kept: message.note }); });
        return true;
    }
    if (message && message.ask === "open on press") {
        opens = true;
        reply({});
        return false;
    }
    if (message && message.ask === "heard") {
        reply({ heard: heard.join(", ") });
        return false;
    }
    if (message && message.ask === "call") {
        chrome.sidePanel[message.name](message.details).then(
            function (answer) { reply({ answer: answer === undefined ? null : answer }); },
            function (error) { reply({ error: String(error && error.message || error) }); });
        return true;
    }
});
