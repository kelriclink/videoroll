import { get, post, put, segment } from "./request.js";

const context = (id) => `/subtitle/tasks/${segment(id)}/translation-context`;
const action = (id) => `/tasks/${segment(id)}/actions/subtitle`;

export const subtitleApi = {
  models: (options) => get("/subtitle/models", options),
  autoProfile: (options) => get("/subtitle/auto/profile", options),
  translationSettings: (options) => get("/subtitle/translate/settings", options),
  quality: (id, options) => get(`/subtitle/tasks/${segment(id)}/quality`, options),
  translationContext: (id, options) => get(context(id), options),
  updateTranslationContext: (id, payload, options) => put(context(id), payload, options),
  retranslate: (id, indices, options) => post(`${action(id)}_retranslate`, { indices }, options),
  submit: (id, payload, options) => post(action(id), payload, options),
  resume: (id, options) => post(`${action(id)}_resume`, undefined, options),
};
