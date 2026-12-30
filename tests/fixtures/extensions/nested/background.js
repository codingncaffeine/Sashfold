chrome.runtime.onMessage.addListener(function (message, sender, reply) {
    if (message.told)
        chrome.runtime.sendMessage({ news: message.told }).catch(function () {});
    reply("frame " + (sender.frameId > 0 ? "inside" : "top") + " of " + sender.url.split("/").pop());
});
