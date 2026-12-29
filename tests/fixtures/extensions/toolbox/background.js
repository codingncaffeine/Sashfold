// What a script of the extension's own sends, and what a user script sends,
// are heard by two events: each answers with which it was.
chrome.runtime.onMessage.addListener((message, sender, reply) => {
    reply("own:" + message.hello);
});
chrome.runtime.onUserScriptMessage.addListener((message, sender, reply) => {
    reply("user:" + message.hello + ":" + (sender.tab ? "tab" : "no tab") + ":" + ("userScript" in sender));
});
