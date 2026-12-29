// In the page and in the frames it fills in itself.
chrome.runtime.sendMessage({ kind: "written", where: location.href.startsWith("about:") ? "a frame the page wrote" : "the page" });
