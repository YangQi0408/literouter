import { previewMapping } from './model-map-preview'

self.onmessage = ({ data }) => {
  try { self.postMessage({ name: previewMapping(data.name, data.options) }) }
  catch { self.postMessage({ error: true }) }
}
