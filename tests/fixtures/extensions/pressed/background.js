// Says which page the sender's tab shows, and what a look at the tabs tells.
chrome.runtime.onMessage.addListener((message, sender, answer) => {
    chrome.tabs.query({ active: true, currentWindow: true }).then(([front]) => {
        answer(sender.tab.url.split("/").pop() + " " + sender.tab.status + " " + (front.url === undefined ? "unknown" : "known"));
    });
    return true;
});
