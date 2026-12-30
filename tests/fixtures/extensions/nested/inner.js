// In a frame of its extension's origin the page has the extension API: it
// is answered, and it hears. In a sandboxed one its origin is no one's.
// What it found it tells the page it is in.
function say(words)
{
    document.getElementById("out").textContent = words;
    parent.postMessage(words, "*");
}
if (typeof chrome === "undefined" || !chrome.runtime || !chrome.runtime.id) {
    say("A frame has no API.");
} else {
    chrome.runtime.onMessage.addListener(function (message) {
        if (message.news)
            say("A frame heard " + message.news + ".");
    });
    chrome.runtime.sendMessage({ hello: true }).then(function (answer) {
        say(chrome.runtime.getManifest().name + " answered a " + answer + ".");
    });
}
