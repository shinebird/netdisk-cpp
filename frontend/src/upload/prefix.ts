import {sha256} from '@noble/hashes/sha2.js'
import {bytesToHex} from '@noble/hashes/utils.js'

// The candidate is disposable. Only a matching server checkpoint advances the prefix.
export class Prefix {
  private confirmed = sha256.create()
  private next?: ReturnType<typeof sha256.create>
  private end = 0
  offset = 0

  digest() {
    return bytesToHex(this.confirmed.clone().digest())
  }

  restore(bytes:Uint8Array) {
    this.confirmed.update(bytes)
    this.offset += bytes.length
  }

  async prepare(buffer:ArrayBuffer, native = true) {
    const data = new Uint8Array(buffer)
    if (!data.length) throw new Error('分段不能为空')
    const independent = this.offset && native && globalThis.crypto?.subtle
      ? crypto.subtle.digest('SHA-256', buffer) : undefined
    const next = this.confirmed.clone()
    for (let i = 0; i < data.length; i += 256 * 1024)
      next.update(data.subarray(i, i + 256 * 1024))
    const prefix = bytesToHex(next.clone().digest())
    // The first part is itself the whole prefix.
    const part = !this.offset ? prefix : bytesToHex(
      independent ? new Uint8Array(await independent) : sha256(data))
    this.end = this.offset + data.length
    this.next = next
    return {part, prefix, end:this.end}
  }

  accept(end:number, digest:string) {
    if (!this.next || end !== this.end || bytesToHex(this.next.clone().digest()) !== digest)
      throw new Error('服务器确认的文件前缀不一致')
    this.confirmed = this.next
    this.offset = end
    this.next = undefined
  }
}
