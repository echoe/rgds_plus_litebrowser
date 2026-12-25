import { add } from "./a.js";
class Box { #v = add(20, 22); static kind = "box"; get v(){ return this.#v; } }
const li = document.createElement("li"); li.textContent = "external module: " + new Box().v + " " + Box.kind + " " + (import.meta.url.slice(-6));
document.getElementById("r").appendChild(li);
console.log("MODTEST external module ok " + new Box().v);
