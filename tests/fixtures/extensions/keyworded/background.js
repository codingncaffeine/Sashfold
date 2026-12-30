// Every event of the address bar is written down for the popup to ask for.
const heard = [];
chrome.runtime.onMessage.addListener((message, sender, answer) => {
    if (message.first !== undefined)
        chrome.omnibox.setDefaultSuggestion({ description: message.first }).then(() => answer("set"), error => answer(error.message));
    else
        answer(heard.splice(0).join("; "));
    return true;
});
let late;
chrome.omnibox.onInputStarted.addListener(() => heard.push("started"));
chrome.omnibox.onInputCancelled.addListener(() => heard.push("cancelled"));
chrome.omnibox.onDeleteSuggestion.addListener(text => heard.push(`deleted ${text}`));
chrome.omnibox.onInputChanged.addListener((text, suggest) => {
    heard.push(`changed "${text}"`);
    // An answer to what is no longer there is not shown.
    if (late)
        late([{ content: "late", description: "Too late" }]);
    late = suggest;
    if (text.includes("?"))
        suggest([{ content: "bad", description: "<match>never closed" }]);
    else if (text)
        suggest([
            { content: `${text}/one`, description: `One &lt;<match>${text}</match>&gt; <dim>&amp; more</dim>` },
            { content: `${text}/two`, description: "Two", deletable: true },
        ]);
});
chrome.omnibox.onInputEntered.addListener(async (text, disposition) => {
    const [tab] = await chrome.tabs.query({ active: true });
    const title = await chrome.scripting.executeScript({ target: { tabId: tab.id }, func: () => document.title }).then(([one]) => one.result, error => error.message);
    heard.push(`entered "${text}" ${disposition} on ${title}`);
});
