// Run with Node supporting TypeScript stripping. No large test file is materialized.
import assert from 'node:assert/strict'
import {createHash, randomBytes} from 'node:crypto'
import {Prefix} from '../src/upload/prefix.ts'

const sha = () => createHash('sha256')
const chunk = 8*1024*1024
const source = randomBytes(chunk)
for (const native of [true,false]) {
  for (const size of [0,1,55,56,63,64,65,377,262143,262144,262145,chunk-1,chunk,chunk+1,chunk*3+377]) {
    const hash = new Prefix(), ref = sha()
    for (let pos=0; pos<size; pos+=chunk) {
      const buf = Uint8Array.from(source.subarray(0,size-pos))
      const step = await hash.prepare(buf.buffer, native)
      assert.equal(step.part, sha().update(buf).digest('hex'))
      assert.equal(hash.digest(),ref.copy().digest('hex'))
      assert.throws(()=>hash.accept(step.end, '0'.repeat(64)))
      ref.update(buf)
      assert.equal(step.prefix, ref.copy().digest('hex'))
      assert.deepEqual(await hash.prepare(buf.buffer, native),step)
      hash.accept(step.end,step.prefix)
      assert.throws(()=>hash.accept(step.end, step.prefix))
    }
    assert.equal(hash.offset,size)
    assert.equal(hash.digest(),ref.digest('hex'))
  }
}
console.log('PASS SHA-256 padding, chunk boundaries, replay, rollback, Web Crypto and JS fallback')
if (!process.argv.includes('--quick')) {
  const hash = new Prefix(), ref = sha()
  for (let i=0; i<512; ++i) {
    hash.restore(source)
    ref.update(source)
    assert.equal(hash.digest(),ref.copy().digest('hex'))
  }
  const tail = Uint8Array.from(source.subarray(0,377))
  const step = await hash.prepare(tail.buffer)
  hash.accept(step.end, step.prefix)
  assert.equal(hash.offset,2**32+377)
  assert.equal(hash.digest(),ref.update(tail).digest('hex'))
  console.log('PASS restored prefix at 4 GiB + 377 bytes')
}
