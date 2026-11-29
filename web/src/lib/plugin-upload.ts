const MAX_FILE = 512 * 1024
const MAX_PACKAGE = 4 * 1024 * 1024
const MAX_FILES = 128

const isScript = (path: string) => /\.m?js$/.test(path)

export function selectPluginFiles(files: readonly File[], directory: boolean) {
  if (!directory && files.length !== 1) return null
  const folder = directory ? files[0]?.webkitRelativePath.split('/')[0] : undefined
  if (directory && !folder) return null
  const selected = []
  for (const file of files) {
    if (directory && !file.webkitRelativePath.startsWith(`${folder}/`)) return null
    const path = directory ? file.webkitRelativePath.slice(folder!.length + 1) : file.name
    if (path.split('/').some((part) => part === 'node_modules' || part === '.git')) continue
    if (isScript(path) || (directory && (path === 'literouter.json' || path === 'package.json'))) selected.push({ path, file })
  }
  if (!selected.some(({ path }) => isScript(path)) || selected.length > MAX_FILES ||
      selected.some(({ path, file }) => (isScript(path) && file.size === 0) || file.size > MAX_FILE) ||
      selected.reduce((sum, { file }) => sum + file.size, 0) > MAX_PACKAGE) return null
  return { folder, files: selected }
}
