-- Generic PipeWire/WirePlumber volume-to-LADSPA synchronizer for speaker-tune.
-- Expects optional table `SPEAKER_TUNE_ENDPOINTS = { { node_target = "...", filter_name = "..." }, ... }`.
-- Nodes stamped with `speaker-tune.filter-name` by PipeWire node.rules are matched directly.

local endpoints = SPEAKER_TUNE_ENDPOINTS or {}
local DB_COEFF = 8.685889638065037 -- 20 / ln(10)
local MIN_DB = -96.0
local MAX_DB = 0.0
local DEDUP_DB = 0.15

local function ere_to_lua_pattern(ere)
	local out = { "^" }
	local i = 1
	local len = #ere
	while i <= len do
		local c = ere:sub(i, i)
		if c == "\\" and i < len then
			local nxt = ere:sub(i + 1, i + 1)
			if nxt:match("[%^%$%(%)%%%.%[%]%*%+%-%?]") then
				out[#out + 1] = "%" .. nxt
			else
				out[#out + 1] = nxt
			end
			i = i + 2
		elseif c == "%" or c == "-" then
			out[#out + 1] = "%" .. c
			i = i + 1
		else
			out[#out + 1] = c
			i = i + 1
		end
	end
	out[#out + 1] = "$"
	return table.concat(out)
end

local compiled_eps = {}
for _, ep in ipairs(endpoints) do
	local tgt = ep.node_target
	if type(tgt) == "string" and tgt ~= "" then
		local item = {
			node_target = tgt,
			filter_name = ep.filter_name or "speaker_tune",
		}
		if tgt:sub(1, 1) == "~" then
			item.lua_pat = ere_to_lua_pattern(tgt:sub(2))
		end
		compiled_eps[#compiled_eps + 1] = item
	end
end

local function resolve_filter_name(node)
	local props = node.properties
	if not props then
		return nil
	end
	local stamped = props["speaker-tune.filter-name"]
	if type(stamped) == "string" and stamped ~= "" then
		return stamped
	end
	local node_name = props["node.name"]
	if type(node_name) ~= "string" or node_name == "" then
		return nil
	end
	for _, ep in ipairs(compiled_eps) do
		if ep.lua_pat then
			if node_name:match(ep.lua_pat) then
				return ep.filter_name
			end
		elseif node_name == ep.node_target then
			return ep.filter_name
		end
	end
	return nil
end

local function extract_volume_db(mixer, vol_tbl)
	if type(vol_tbl) ~= "table" then
		return nil
	end
	local max_val = nil
	local ch_vols = vol_tbl.channelVolumes
	if type(ch_vols) == "table" then
		for _, cv in pairs(ch_vols) do
			local v = (type(cv) == "table") and cv.volume or cv
			if type(v) == "number" and (max_val == nil or v > max_val) then
				max_val = v
			end
		end
	end
	if max_val == nil and type(vol_tbl.volume) == "number" then
		max_val = vol_tbl.volume
	end
	if max_val == nil then
		return nil
	end
	local amp = max_val
	if mixer["scale"] == "cubic" then
		amp = amp * amp * amp
	end
	if amp <= 1e-5 then
		return MIN_DB
	end
	local db = DB_COEFF * math.log(amp)
	if db < MIN_DB then
		db = MIN_DB
	elseif db > MAX_DB then
		db = MAX_DB
	end
	return db
end

local keep_alive = {}

local function read_current_param(node, key)
	for pod in node:iterate_params("Props") do
		local p = pod:parse()
		local params = p and p.properties and p.properties.params
		if type(params) == "table" then
			if type(params[key]) == "number" then
				return params[key]
			end
			for i = 1, #params, 2 do
				if params[i] == key and type(params[i + 1]) == "number" then
					return params[i + 1]
				end
			end
		end
	end
	return nil
end

local function start_with_mixer(mixer)
	local tracked = {}
	local last_db = {}

	local function sync_node(id, force)
		local entry = tracked[id]
		if not entry then
			return
		end
		local ok, vol_tbl = pcall(function()
			return mixer:call("get-volume", id)
		end)
		if not ok or not vol_tbl then
			return
		end
		local db = extract_volume_db(mixer, vol_tbl)
		if db == nil then
			return
		end
		local cur = read_current_param(entry.node, entry.key)
		if cur ~= nil then
			if math.abs(cur - db) < DEDUP_DB then
				last_db[id] = cur
				return
			end
		else
			local prev = last_db[id]
			if not force and prev ~= nil and math.abs(db - prev) < DEDUP_DB then
				return
			end
		end
		local pod = Pod.Object {
			"Spa:Pod:Object:Param:Props", "Props",
			params = Pod.Struct { entry.key, db },
		}
		entry.node:set_param("Props", pod)
		last_db[id] = db
	end

	local om = ObjectManager {
		Interest {
			type = "node",
		},
	}

	om:connect("object-added", function(_, node)
		local filter_name = resolve_filter_name(node)
		if not filter_name then
			return
		end
		local id = node["bound-id"]
		if not id then
			return
		end
		tracked[id] = {
			node = node,
			key = filter_name .. ":System Volume dB",
		}
		node:connect("state-changed", function(n, _old, new)
			if new == "running" or new == "idle" then
				local nid = n["bound-id"]
				if nid and tracked[nid] then
					sync_node(nid, true)
				end
			end
		end)
		node:connect("params-changed", function(n, param_name)
			if param_name == "Props" then
				local nid = n["bound-id"]
				if nid and tracked[nid] then
					sync_node(nid, false)
				end
			end
		end)
		sync_node(id, true)
	end)

	om:connect("object-removed", function(_, node)
		local id = node["bound-id"]
		if id then
			tracked[id] = nil
			last_db[id] = nil
		end
	end)

	mixer:connect("changed", function(_, id)
		if not om then
			return
		end
		if id and tracked[id] then
			sync_node(id, false)
		end
	end)

	keep_alive.om = om
	keep_alive.mixer = mixer
	keep_alive.tracked = tracked
	om:activate()
end

local preloaded_mixer = Plugin.find("mixer-api")
if preloaded_mixer then
	start_with_mixer(preloaded_mixer)
else
	Core.require_api("mixer", start_with_mixer)
end
