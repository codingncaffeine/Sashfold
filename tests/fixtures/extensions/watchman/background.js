// Listens to every request and answers for some: one host's are refused,
// one script is read from this package in place of the page's, and one
// answer comes by a promise. What it heard is told to whoever asks. (Its own
// pages and files are let through: "<all_urls>" names those too.)
const seen = [];

chrome.webRequest.onBeforeRequest.addListener(details => {
    if (!details.url.startsWith("http"))
        return;
    seen.push("before:" + details.type + ":" + details.url + ":" + (details.tabId > 0) + ":" + details.method);
    if (details.url.startsWith("http://swap.test/"))
        return { redirectUrl: chrome.runtime.getURL("swapped.js") };
    if (details.url.startsWith("http://slow.test/"))
        return Promise.resolve().then(() => ({ cancel: true }));
    return { cancel: true };
}, { urls: ["<all_urls>"] }, ["blocking"]);

chrome.webRequest.onErrorOccurred.addListener(details => {
    seen.push("error:" + details.url + ":" + details.error);
}, { urls: ["*://*.test/*"] });

// Pictures of one host only.
chrome.webRequest.onBeforeRequest.addListener(details => {
    seen.push("picture:" + details.url);
}, { urls: ["*://pictures.test/*"], types: ["image"] });

chrome.runtime.onMessage.addListener((message, sender, respond) => {
    if (message === "seen")
        respond(seen.splice(0));
    else if (message === "refuse")
        respond(String((() => { try { chrome.webRequest.onBeforeRequest.addListener(() => {}, { urls: ["not a pattern"] }); return "added"; } catch (error) { return error.message; } })()));
});
