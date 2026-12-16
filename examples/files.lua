return mcp(function(m, files)
    local bytes, count = 0, 0
    for _, entry in ipairs(files.ls(".")) do
        if entry.kind == "file" and entry.name:match("%.lua$") then
            local size = files.size(entry.relpath)
            local first = files.read(entry.relpath, 0, 64)
            assert(first.bytes_read == math.min(64, size))
            bytes = m.calc.add{a=bytes, b=size}
            count = count + 1
        end
    end
    return {files=count, bytes=bytes}
end)
