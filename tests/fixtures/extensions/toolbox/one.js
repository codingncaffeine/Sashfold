globalThis.one = true;
// A shadow tree the page closed is open to an extension's script.
document.addEventListener("DOMContentLoaded", () => {
    const host = document.getElementById("host");
    const inside = chrome.dom.openOrClosedShadowRoot(host);
    console.log("shadow:" + (inside ? inside.textContent : inside) + ":" + host.shadowRoot + ":" + chrome.dom.openOrClosedShadowRoot(document.body) + " (end)");
});
