// Input is already normalized to Responses by literouter. The native
// transport binds credentials and destination independently of this hook.
export function codexRequest(body) {
  const out = { ...body, store: false, stream: true };
  out.instructions ??= '';
  out.input ??= [];
  for (const field of ['previous_response_id', 'max_output_tokens', 'temperature', 'top_p', 'metadata', 'user']) {
    delete out[field];
  }
  return out;
}
