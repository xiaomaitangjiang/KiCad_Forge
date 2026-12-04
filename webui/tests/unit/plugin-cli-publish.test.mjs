import assert from 'node:assert/strict'
import fs from 'node:fs'
import os from 'node:os'
import path from 'node:path'
import {test} from 'node:test'
import {beginPublish} from '../../packages/plugin-cli/src/publish.mjs'

test('publisher retains live chunks, restores a failed generation and preserves unrelated files', t => {
  const root = fs.mkdtempSync(path.join(os.tmpdir(), 'kiforge-publish-'))
  t.after(() => fs.rmSync(root,{recursive:true,force:true}))
  const output = path.join(root,'dist')
  const pub = beginPublish(output)
  try {
    assert.throws(() => beginPublish(output), /busy/)
    fs.mkdirSync(output)
    fs.writeFileSync(path.join(output,'keep.txt'),'user')
    const write = (name, value) => {
      const file = path.join(pub.staging,name)
      fs.mkdirSync(path.dirname(file),{recursive:true})
      fs.writeFileSync(file,value)
    }
    for (const generation of ['a','b','c']) {
      const chunk = 'chunks/' + generation + '.js'
      const files = [chunk,'index.js']
      if (generation !== 'c') files.push('style.css')
      for (const f of files) write(f,generation)
      pub.publish(files,[])
    }
    assert.deepEqual(fs.readdirSync(path.join(output,'chunks')).sort(), ['a.js','b.js','c.js'])
    assert.equal(fs.existsSync(path.join(output,'style.css')),false)
    write('style.css','broken')
    assert.throws(() => pub.publish(['style.css','index.js'],[]), /ENOENT/)
    assert.equal(fs.existsSync(path.join(output,'style.css')),false)
    assert.equal(fs.readFileSync(path.join(output,'index.js'),'utf8'),'c')
  } finally { pub.close() }
  assert.deepEqual(fs.readdirSync(path.join(output,'chunks')),['c.js'])
  assert.equal(fs.readFileSync(path.join(output,'keep.txt'),'utf8'),'user')
})
