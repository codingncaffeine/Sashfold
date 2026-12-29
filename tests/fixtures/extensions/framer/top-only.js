// In the page's own document, and in none of its frames.
document.documentElement.dataset.topOnly = (document.documentElement.dataset.topOnly || "") + "x";
window.addEventListener("message", function (event) {
    if (event.data === "report") {
        chrome.runtime.sendMessage({ kind: "heard" }).then(function (all) {
            document.documentElement.dataset.heard = JSON.stringify(all.heard);
            document.documentElement.dataset.written = all.written.join(" | ");
            document.documentElement.dataset.navigated = all.navigated.join(" | ");
        });
    } else if (event.data === "ask") {
        chrome.runtime.sendMessage({ kind: "ask" }).then(function (answer) {
            document.documentElement.dataset.asked = JSON.stringify(answer);
        });
    }
});
