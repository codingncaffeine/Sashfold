// In every frame of the page: says where it is and what it found there, and
// answers when asked.
const frameName = document.documentElement.dataset.name || "unnamed";
chrome.runtime.sendMessage({ kind: "here", about: {
    name: frameName,
    top: window === window.top,
    early: String(document.documentElement.dataset.early),
    now: String(document.documentElement.dataset.pageRan),
    api: typeof chrome.runtime.id + "/" + typeof window.frameScriptRan,
    topOnly: String(document.documentElement.dataset.topOnly),
    color: getComputedStyle(document.getElementById("marked")).color,
} }).then(function (frame) {
    document.documentElement.dataset.framerFrame = String(frame);
});
chrome.runtime.onMessage.addListener(function (message, sender, sendResponse) {
    if (message.kind === "who")
        sendResponse(frameName);
});
