const descriptions={Monitor:"Share a dedicated display as a camera feed.",Window:"Route an application window without sharing an entire desktop.",Webcam:"Configure a physical webcam as a named virtual camera."};
document.querySelectorAll(".source").forEach(button=>button.addEventListener("click",()=>{document.querySelectorAll(".source").forEach(item=>{item.classList.toggle("active",item===button);item.setAttribute("aria-pressed",String(item===button));});document.getElementById("output-name").textContent=button.dataset.source+" Camera";document.getElementById("source-detail").textContent=descriptions[button.dataset.source];}));
const dialog=document.getElementById("lightbox"), large=document.getElementById("large-image");
document.querySelectorAll(".image-button").forEach(button=>button.addEventListener("click",()=>{large.src=button.dataset.image;large.alt=button.querySelector("img").alt;dialog.showModal();}));
document.getElementById("close").addEventListener("click",()=>dialog.close());
dialog.addEventListener("click",event=>{if(event.target===dialog)dialog.close();});
