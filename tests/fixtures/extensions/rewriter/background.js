// What each address is answered with is rewritten in a way of its own; what
// went wrong or is worth telling is what /log is answered with.
const log = [];
const encoder = new TextEncoder();
const text = data => new TextDecoder().decode(data);
const say = (filter, words) => filter.write(encoder.encode(words));

// A few turns of the event loop, whatever its clock does meanwhile.
async function turns()
{
    for (let i = 0; i < 5; ++i) {
        await new Promise(done => {
            const channel = new MessageChannel();
            channel.port1.onmessage = done;
            channel.port2.postMessage(0);
        });
    }
}

function appends(requestId, words)
{
    const filter = browser.webRequest.filterResponseData(requestId);
    filter.ondata = event => filter.write(event.data);
    filter.onstop = () => { say(filter, words); filter.close(); };
    filter.onerror = () => log.push(words + " " + filter.status + ": " + filter.error);
    return filter;
}

function tries(what)
{
    try {
        what();
        return "went";
    } catch (error) {
        return "threw";
    }
}

const rewrites = {
    "/page"(requestId) {
        const filter = browser.webRequest.filterResponseData(requestId);
        let whole = "";
        filter.ondata = event => { whole += text(event.data); };
        filter.onstop = () => { say(filter, whole.replace(/<script.*?<\/script>/g, "").replace("as it was", "as it is now")); filter.close(); };
    },
    "/around"(requestId) {
        const filter = browser.webRequest.filterResponseData(requestId);
        const seen = [filter.status];
        filter.addEventListener("start", () => { seen.push(filter.status); say(filter, "<"); });
        filter.addEventListener("data", event => { seen.push(event.data instanceof ArrayBuffer); filter.write(new Uint8Array(event.data)); });
        filter.addEventListener("stop", () => {
            seen.push(filter.status);
            say(filter, ">");
            filter.close();
            seen.push(filter.status, tries(() => filter.close()), tries(() => say(filter, "late")), tries(() => filter.disconnect()));
            log.push("around " + seen.join(" "));
        });
    },
    // Only its first piece is this one's to change.
    "/long"(requestId) {
        const filter = browser.webRequest.filterResponseData(requestId);
        filter.ondata = () => { say(filter, "cut:"); filter.disconnect(); };
        filter.onstop = () => log.push("long was told of its end");
    },
    "/left"(requestId) {
        const filter = browser.webRequest.filterResponseData(requestId);
        filter.onstart = () => filter.disconnect();
        filter.ondata = () => log.push("left was handed something");
    },
    "/slow"(requestId) {
        const filter = browser.webRequest.filterResponseData(requestId);
        let held = true;
        filter.onstart = () => {
            filter.suspend();
            log.push("slow " + filter.status);
            turns().then(() => { held = false; filter.resume(); });
        };
        filter.ondata = event => { if (!held) filter.write(event.data); };
        filter.onstop = async () => {
            await turns();
            say(filter, "!");
            filter.close();
        };
    },
    // The one asked for last is handed the answer first.
    "/two"(requestId) {
        appends(requestId, "1");
        appends(requestId, "2");
    },
    "/from"(requestId) { appends(requestId, "from"); },
    "/to"(requestId) { appends(requestId, "+to"); },
    "/empty"(requestId) { appends(requestId, "something"); },
    "/unknown"() { appends("999999", "unknown"); },
    // Its own machine's address, and one whose name is the proxy's to look up.
    "/names"(requestId) {
        const filter = browser.webRequest.filterResponseData(requestId);
        filter.onstop = async () => {
            const own = await browser.dns.resolve("localhost", ["canonical_name"]);
            const other = await browser.dns.resolve("site.test").catch(error => error.message);
            const loopback = own.addresses.length > 0 && own.addresses.every(address => address === "::1" || address.startsWith("127."));
            say(filter, [loopback, typeof own.canonicalName, own.isTRR, other].join(" "));
            filter.close();
        };
    },
    "/log"(requestId) {
        const filter = browser.webRequest.filterResponseData(requestId);
        filter.onstop = () => { say(filter, log.join("; ")); filter.close(); };
    },
};

browser.webRequest.onBeforeRequest.addListener(details => {
    const rewrite = rewrites[new URL(details.url).pathname];
    if (rewrite !== undefined)
        rewrite(details.requestId);
}, { urls: ["http://site.test/*"] }, ["blocking"]);

browser.webRequest.onHeadersReceived.addListener(details => {
    if (details.url.endsWith("/headers"))
        appends(details.requestId, " by its headers");
}, { urls: ["http://site.test/*"] }, ["blocking", "responseHeaders"]);

// One that is only told of a request may not filter it.
browser.webRequest.onBeforeRequest.addListener(details => {
    if (details.url.endsWith("/told"))
        appends(details.requestId, "told");
}, { urls: ["http://told.test/*"] });
