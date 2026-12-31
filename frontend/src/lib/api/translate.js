import { get, post, put, remove, segment } from "./request.js";

const providers = "/subtitle/translate/model-providers";
const settings = "/subtitle/translate/settings";

export const translateApi = {
  modelProviders: (options) => get(providers, options),
  saveModelProvider: (providerId, payload, options) => providerId
    ? put(`${providers}/${segment(providerId)}`, payload, options)
    : post(providers, payload, options),
  removeModelProvider: (id, options) => remove(`${providers}/${segment(id)}`, options),
  remoteProviderModels: (id, options) => get(`${providers}/${segment(id)}/remote-models`, options),
  settings: (options) => get(settings, options),
  updateSettings: (payload, options) => put(settings, payload, options),
  embeddingModels: (modelDir, options) => post("/subtitle/embedding/models/list", { model_dir: modelDir }, options),
  agentSkills: (options) => get("/subtitle/agent/skills", options),
  embeddingRuntime: (options) => get("/subtitle/embedding/runtime", options),
  rebuildEmbeddings: (limit = 10000, options) => post("/subtitle/knowledge/rebuild-embeddings", { limit }, options),
  downloadEmbeddingModel: (payload, options) => post("/subtitle/embedding/models/download", payload, options),
  testEmbedding: (payload, options) => post("/subtitle/embedding/test", payload, options),
  testTranslation: (payload, options) => post("/subtitle/translate/test", payload, options),
};
