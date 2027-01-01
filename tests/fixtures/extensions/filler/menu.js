// A menu in a shadow tree the page cannot reach into, and a frame of the
// extension's own; both count the reader's presses.
const host = document.createElement("filler-menu");
host.style.cssText = "position: absolute; left: 20px; top: 20px; z-index: 10";
const tree = host.attachShadow({ mode: "closed" });
tree.innerHTML = "<div style='width: 200px; height: 60px; background: #fff; border: 1px solid #000'>"
    + "<button style='width: 200px; height: 60px; opacity: 0'></button></div>";
tree.querySelector("button").addEventListener("click", event => {
    if (event.isTrusted)
        document.documentElement.dataset.menu = Number(document.documentElement.dataset.menu || 0) + 1;
});
document.body.append(host);
const frame = document.createElement("iframe");
frame.src = chrome.runtime.getURL("frame.html");
frame.style.cssText = "position: absolute; left: 20px; top: 120px; width: 200px; height: 60px; border: 0";
document.body.append(frame);
