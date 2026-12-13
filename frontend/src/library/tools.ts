const toolsPath = '/vendor/library-tools.js';

export function loadLibraryTools(): Promise<typeof import('../library-tools')> {
  return import(toolsPath);
}
