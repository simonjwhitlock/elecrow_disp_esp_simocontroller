document.addEventListener("DOMContentLoaded", () => {
    loadGallery();

    const dropZone = document.getElementById("drop-zone");
    const fileInput = document.getElementById("file-input");

    dropZone.addEventListener("click", () => fileInput.click());

    dropZone.addEventListener("dragover", (e) => {
        e.preventDefault();
        dropZone.classList.add("drop-zone--over");
    });

    ["dragleave", "dragend"].forEach(type => {
        dropZone.addEventListener(type, (e) => {
            dropZone.classList.remove("drop-zone--over");
        });
    });

    dropZone.addEventListener("drop", (e) => {
        e.preventDefault();
        if (e.dataTransfer.files.length) {
            fileInput.files = e.dataTransfer.files;
            uploadFile(fileInput.files[0]);
        }
        dropZone.classList.remove("drop-zone--over");
    });

    fileInput.addEventListener("change", (e) => {
        if (fileInput.files.length) {
            uploadFile(fileInput.files[0]);
        }
    });
});

function uploadFile(file) {
    if (!file.type.match('image.*')) {
        alert("Please select an image or GIF");
        return;
    }

    const formData = new FormData();
    formData.append("file", file);

    const progressBar = document.getElementById("progress-bar");
    const progress = document.getElementById("progress");
    progressBar.style.display = "block";
    progress.style.width = "0%";

    const xhr = new XMLHttpRequest();
    xhr.open("POST", "/api/upload", true);

    xhr.upload.onprogress = function(e) {
        if (e.lengthComputable) {
            const percentComplete = (e.loaded / e.total) * 100;
            progress.style.width = percentComplete + "%";
        }
    };

    xhr.onload = function() {
        if (xhr.status == 200) {
            progress.style.width = "100%";
            setTimeout(() => {
                progressBar.style.display = "none";
                loadGallery();
            }, 1000);
        } else {
            alert("Error uploading file");
            progressBar.style.display = "none";
        }
    };

    xhr.send(formData);
}

function loadGallery() {
    fetch("/api/images")
        .then(res => res.json())
        .then(data => {
            const grid = document.getElementById("gallery-grid");
            grid.innerHTML = "";
            data.files.forEach(file => {
                const item = document.createElement("div");
                item.className = "media-item";
                
                const name = document.createElement("p");
                name.textContent = file.replace("/", "");
                
                const actions = document.createElement("div");
                actions.className = "action-buttons";
                
                const playBtn = document.createElement("button");
                playBtn.className = "btn-small btn-play";
                playBtn.textContent = "Cast";
                playBtn.onclick = () => displayMedia(file);
                
                const delBtn = document.createElement("button");
                delBtn.className = "btn-small btn-delete";
                delBtn.textContent = "Del";
                delBtn.onclick = () => deleteMedia(file);
                
                actions.appendChild(playBtn);
                actions.appendChild(delBtn);
                
                item.appendChild(name);
                item.appendChild(actions);
                
                grid.appendChild(item);
            });
        });
}

function displayMedia(file) {
    fetch("/api/display", {
        method: "POST",
        headers: { "Content-Type": "application/x-www-form-urlencoded" },
        body: "file=" + encodeURIComponent(file)
    });
}

function deleteMedia(file) {
    if(confirm("Delete " + file + "?")) {
        fetch("/api/image?file=" + encodeURIComponent(file), { method: "DELETE" })
            .then(() => loadGallery());
    }
}

function startSlideshow() {
    const interval = document.getElementById("interval").value;
    fetch("/api/slideshow", {
        method: "POST",
        headers: { "Content-Type": "application/x-www-form-urlencoded" },
        body: "action=start&interval=" + encodeURIComponent(interval)
    });
}

function stopSlideshow() {
    fetch("/api/slideshow", {
        method: "POST",
        headers: { "Content-Type": "application/x-www-form-urlencoded" },
        body: "action=stop"
    });
}
