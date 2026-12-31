import { post } from "./request.js";

export const desktopApi = {
  createGrant: (payload, options) => post("/desktop/grants", payload, options),
};
