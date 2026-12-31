// The first word of a page that has only begun.
chrome.runtime.sendMessage("begun").then(told => { document.documentElement.dataset.told = told; });
