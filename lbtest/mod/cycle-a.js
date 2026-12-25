import { cycB } from "./cycle-b.js";
export function cycA(){ return "A>" + cycB(); }
export function leaf(){ return "leaf"; }
