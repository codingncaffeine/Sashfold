// What it heard of its own permissions, for the popup to read.
var heard = [];
chrome.permissions.onAdded.addListener(function (access) { heard.push("added " + JSON.stringify(access)); });
chrome.permissions.onRemoved.addListener(function (access) { heard.push("removed " + JSON.stringify(access)); });
chrome.runtime.onMessage.addListener(function (message, sender, reply) { reply(heard.splice(0).join(" | ")); });
