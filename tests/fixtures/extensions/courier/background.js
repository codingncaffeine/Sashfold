const seen = [];
let installed = false;
self.oninstall = event => { installed = true; event.addRoutes({ condition: { urlPattern: "*" }, source: "fetch-event" }); };
self.onfetch = event => {
    const url = new URL(event.request.url);
    seen.push(url.pathname.slice(1) + ":" + event.request.destination);
    if (url.pathname === "/data")
        event.respondWith(new Promise(done => setTimeout(done, 20)).then(() => new Response("var given = " + JSON.stringify({ word: url.searchParams.get("word"), installed }))));
    else if (url.pathname === "/moved.js")
        event.respondWith(Response.redirect("/late.js"));
    else if (url.pathname === "/bad")
        event.respondWith(Response.error());
    else if (url.pathname === "/echo")
        event.respondWith(event.request.text().then(text => new Response(event.request.method + " " + text, { status: 201, headers: { "x-kind": "echo" } })));
};
self.onmessage = async event => {
    if (event.data === "seen")
        event.source.postMessage(seen);
    else if (event.data === "clients")
        for (const client of await clients.matchAll({ includeUncontrolled: true, type: "window" }))
            client.postMessage(client.url.split("/").pop());
    else
        event.ports[0].postMessage({ back: event.data, sum: new Uint8Array(event.data.bytes).reduce((a, b) => a + b) });
};
