// The document shown nowhere: it parses what it is sent and says what it found.
chrome.runtime.onMessage.addListener((message, sender, reply) => {
    if (typeof message.parse !== "string")
        return false;
    const parsed = new DOMParser().parseFromString(message.parse, "text/html");
    reply(parsed.querySelectorAll("li").length + " items, " + parsed.title);
    return false;
});
