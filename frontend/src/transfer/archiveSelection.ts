// Preview only. The server derives and validates every archive name independently.
export function normalized(path:string){
  return path.replaceAll('\\','/').replace(/\/+/g,'/').replace(/\/\.(?=\/|$)/g,'').replace(/\/$/,'')
}
export function archivePreview(selected:Iterable<{absolutePath:string;isDirectory?:boolean}>,base:string){
  const prefix=normalized(base)+'/'
  const names:string[]=[]
  for(const item of selected){
    const path=normalized(item.absolutePath)
    if(!path.startsWith(prefix)||path===prefix||path.split('/').includes('..'))return []
    names.push(path.slice(prefix.length)+(item.isDirectory?'/':''))
    if(names.length===20)break
  }
  return names
}

export function archiveSelection(paths:string[],basePath?:string){
  return basePath===undefined?{paths}:{tree:{basePath,paths}}
}
