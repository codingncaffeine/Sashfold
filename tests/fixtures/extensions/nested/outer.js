addEventListener("message", function (event) {
    document.getElementById("said").appendChild(document.createElement("p")).textContent = event.data + " Origin " + (event.origin === "null" ? "none" : "its own");
});
