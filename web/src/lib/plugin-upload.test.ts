import { describe, expect, it } from 'vitest'
import { selectPluginFiles } from './plugin-upload'

function file(name: string, webkitRelativePath = '', size = 12): File {
  return { name, size, webkitRelativePath } as File
}

describe('selectPluginFiles', () => {
  it('selects one standalone script', () => {
    expect(selectPluginFiles([file('demo.middleware.js')], false)?.files.map(({ path }) => path)).toEqual(['demo.middleware.js'])
    expect(selectPluginFiles([file('plugin.zip')], false)).toBeNull()
    expect(selectPluginFiles([file('empty.mjs', '', 0)], false)).toBeNull()
    expect(selectPluginFiles([file('a.js'), file('b.js')], false)).toBeNull()
  })

  it('keeps relative imports and manifests without sending unrelated files', () => {
    const result = selectPluginFiles([
      file('literouter.json', 'demo/literouter.json'), file('main.mjs', 'demo/main.mjs'),
      file('helper.js', 'demo/src/helper.js'), file('.env', 'demo/.env'),
      file('old.js', 'demo/.git/old.js'), file('dep.js', 'demo/node_modules/dep.js'),
    ], true)
    expect(result?.folder).toBe('demo')
    expect(result?.files.map(({ path }) => path)).toEqual(['literouter.json', 'main.mjs', 'src/helper.js'])
  })

  it('rejects mixed directories and oversized uploads before reading files', () => {
    expect(selectPluginFiles([file('a.js', 'one/a.js'), file('b.js', 'two/b.js')], true)).toBeNull()
    expect(selectPluginFiles([file('large.js', '', 512 * 1024 + 1)], false)).toBeNull()
    expect(selectPluginFiles(Array.from({ length: 9 }, (_, i) => file(`${i}.js`, `demo/${i}.js`, 512 * 1024)), true)).toBeNull()
    expect(selectPluginFiles(Array.from({ length: 129 }, (_, i) => file(`${i}.js`, `demo/${i}.js`)), true)).toBeNull()
  })
})
