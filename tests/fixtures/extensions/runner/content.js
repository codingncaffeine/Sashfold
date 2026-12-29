// Once the page is at rest: a world of its own, with the part of the API a
// script in a page has, and the page's own tree.
window.runnerOnly = "world";
document.documentElement.dataset.runnerIdle = [typeof window.pageSecret, typeof chrome.runtime.sendMessage, typeof chrome.tabs,
    typeof chrome.storage.local.get, document.readyState, chrome.runtime.id === chrome.runtime.getURL("").split("/")[2]].join(",");
chrome.runtime.onMessage.addListener(function (message, sender, sendResponse) {
    if (message.kind === "title")
        sendResponse({ title: document.title, sender: typeof sender.tab });
});
document.getElementById("b").addEventListener("click", function () {
    chrome.runtime.sendMessage({ kind: "echo", text: "from the page" }, function (answer) {
        document.documentElement.dataset.runnerEcho = answer.echo + ":" + answer.tab + ":" + answer.from.slice(0, 8);
        chrome.runtime.sendMessage({ kind: "ask-back" }).then(function (back) {
            document.documentElement.dataset.runnerBack = back.title + ":" + back.sender;
        });
    });
});
