// For /fake.html of serve.py: a folder window for browsers that have none, or for a script. It gives a folder of the
// browser's own, made to look like a Vita's card; ?plain gives an ordinary folder instead.
window.showDirectoryPicker = async () => {
    const store = await navigator.storage.getDirectory(), plain = location.search === "?plain";
    const card = await store.getDirectoryHandle(plain ? "folder" : "card", { create: true });
    if (!plain) for (const d of ["app", "VitaShell", "data"]) await card.getDirectoryHandle(d, { create: true });
    return card;
};
