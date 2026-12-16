local calc = mcp.calc("a", "b")
local ok, result = pcall(calc.divide, 84, 0)
if not ok then
    if result.kind ~= "tool" or result.code ~= "division_by_zero" then
        error(result)
    end
    result = calc.divide(84, 2)
end
return result
