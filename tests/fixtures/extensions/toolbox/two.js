// A file the manifest lets every page have, fetched from a script in a
// page; and how often the file the two entries share has run.
fetch(chrome.runtime.getURL("open.txt")).then(answer => answer.text(), error => "refused: " + error.message).then(text => {
    console.log("shared:" + globalThis.sharedRuns + " one:" + globalThis.one + " open:" + text.trim() + " (end)");
});
