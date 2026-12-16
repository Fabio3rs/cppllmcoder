local calc = mcp.calc("a", "b")
local function compute(n)
    return mcp(function()
        return calc.add(1, calc.divide(84, n))
    end)
end

local value, err = compute(0)
if err and err.code == "division_by_zero" then
    return compute(2)
end
return value, err
