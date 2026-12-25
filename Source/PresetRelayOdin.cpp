// Odin 2: PresetRelay handler (spec v0.2 draft). Serves the 260 factory presets that are baked into the binary.
#include "PluginProcessor.h"
#include "FactoryPresetList.h"
#include <PresetRelay.h>
#include <PresetRelayCatalog.h>
#include <atomic>
#include <cstdlib>
#include <map>
#include <unordered_map>

// Defined (non-inline) in gui/FactoryPresetBinaryMapping.h, which is only included by PatchBrowser.cpp.
std::pair<const char *, int> getFactoryPresetBinaryData(const std::string &p_preset);

namespace {
using juce::DynamicObject;
using juce::var;
using presetrelay::LoadOutcome;

const char *kRevision = "odin2-2.4.1-factory";   // the catalog is fixed per build: the revision changes with the version
const char *kDemoPack = "odin-demo-organ";
const char *const kReferenceStateMagic = "PRREF1:";   // starts a reference state (spec Appendix E.1); a real Odin 2 state is XML binary and never starts so
constexpr int kTimeoutMs = 10000;   // what hello promises; the wait for the message thread is shorter so lock wait plus hop stay inside it
constexpr int kHopMs = 5000;
constexpr std::size_t kMaxEntitledItems = 256;

// Access level and load limit. Odin 2 is open source, so by default it shares everything ("open", no throttle).
// PRESETRELAY_ACCESS=catalog|audition|insight|open and PRESETRELAY_LOADS_PER_MINUTE=N exist to try the lower levels in tests; they are read once
// when the first instance starts. A negative or unreadable limit is ignored, so a typo never switches the throttle off.
struct RelayConfig {
	presetrelay::Access access = presetrelay::Access::open;
	int loadsPerMinute = 0;
	RelayConfig() {
		if (const char *a = std::getenv("PRESETRELAY_ACCESS"))
			access = presetrelay::accessFromName(a, presetrelay::Access::open);
		loadsPerMinute = (access == presetrelay::Access::audition || access == presetrelay::Access::insight) ? 10 : 0;
		if (const char *n = std::getenv("PRESETRELAY_LOADS_PER_MINUTE")) {
			char *end = nullptr;
			const long v = std::strtol(n, &end, 10);
			if (end != n && *end == '\0' && v >= 0 && v <= 100000)
				loadsPerMinute = (int)v;
		}
	}
};
const RelayConfig &relayConfig() {
	static const RelayConfig c;
	return c;
}

// Odin 2's own ids -> the spec's shared vocabulary (spec 6, roles).
// Sources in the mod matrix (ModMatrix.cpp setModSource). Anything without a shared name keeps an Odin-specific one.
std::string sourceRole(int s) {
	switch (s) {
	case 100: case 101: case 102: return "vendor.odin.osc" + std::to_string(s - 99);
	case 110: case 111: return "vendor.odin.filter" + std::to_string(s - 109);
	case 200: return "env.amp";
	case 201: return "env.filter";
	case 202: return "env.mod";
	case 203: return "env.global";
	case 300: case 301: case 302: return "lfo." + std::to_string(s - 299);
	case 303: return "lfo.4";
	case 400: return "macro.1";   // XY pad X
	case 401: return "macro.2";   // XY pad Y
	case 402: return "modwheel";
	case 403: return "pitchbend";
	case 404: return "vendor.odin.key";
	case 405: return "velocity";
	case 407: return "vendor.odin.breath";
	case 409: return "aftertouch";   // channel pressure
	case 420: return "vendor.odin.unison_position";
	case 430: return "vendor.odin.arp_mod_1";
	case 435: return "vendor.odin.arp_mod_2";
	case 440: return "sustain";
	case 450: return "vendor.odin.soft_pedal";
	case 999: return "vendor.odin.random";
	case 1000: return "constant";
	default: return "vendor.odin.source" + std::to_string(s);
	}
}
// Destinations in the mod matrix (ModMatrix.cpp setModDestination1/2).
std::string destRole(int d) {
	using std::to_string;
	if (d >= 2 && d < 300) {   // oscillators: tens digit pair = parameter, hundreds digit = oscillator
		const int osc = d / 100 + 1, base = d % 100;
		const std::string o = "osc." + to_string(osc) + ".";
		switch (base) {
		case 2: case 3: return o + "pitch";
		case 4: return o + "level";
		case 10: return o + "pulsewidth";
		case 20: return o + "position";
		case 21: return o + "detune";
		case 22: return o + "spread";
		case 30: return "vendor.odin." + o + "x";
		case 31: return "vendor.odin." + o + "y";
		case 40: return "vendor.odin." + o + "arp_speed";
		case 50: return o + "fm.amount";
		case 51: return "vendor.odin." + o + "carrier_ratio";
		case 52: return "vendor.odin." + o + "modulator_ratio";
		case 60: return o + "lowpass";
		case 61: return o + "highpass";
		}
	}
	if (d >= 301 && d < 600) {   // filters 1 to 3
		const std::string f = "filter." + to_string(d / 100 - 2) + ".";
		switch (d % 100) {
		case 1: return f + "cutoff";
		case 2: return f + "resonance";
		case 3: return f + "gain";
		case 4: return f + "envamount";
		case 5: return f + "velocity";
		case 6: return f + "keytrack";
		case 7: return f + "drive";
		case 10: return "vendor.odin." + f + "sem_transition";
		case 20: return "vendor.odin." + f + "formant_transition";
		case 30: return "vendor.odin." + f + "ringmod";
		}
	}
	if (d >= 601 && d <= 634) {   // envelopes: tens digit = envelope (amp, filter, mod, global), ones digit = stage
		static const char *env[] = {"amp", "filter", "mod", "global"};
		static const char *stage[] = {"", "attack", "decay", "sustain", "release"};
		const int e = (d - 600) / 10, st = d % 10;
		if (e >= 0 && e < 4 && st >= 1 && st <= 4) return std::string("env.") + env[e] + "." + stage[st];
	}
	switch (d) {
	case 651: return "lfo.1.rate"; case 661: return "lfo.2.rate"; case 671: return "lfo.3.rate"; case 681: return "lfo.4.rate";
	case 701: return "fx.delay.time"; case 702: return "fx.delay.feedback"; case 703: return "vendor.odin.delay.hp_freq";
	case 704: return "vendor.odin.delay.dry"; case 705: return "fx.delay.mix";
	case 751: return "fx.phaser.rate"; case 752: return "fx.phaser.depth"; case 753: return "fx.phaser.freq";
	case 754: return "fx.phaser.feedback"; case 755: return "fx.phaser.mix";
	case 801: return "fx.flanger.rate"; case 802: return "fx.flanger.depth"; case 803: return "fx.flanger.feedback"; case 804: return "fx.flanger.mix";
	case 851: return "fx.chorus.rate"; case 852: return "fx.chorus.depth"; case 853: return "fx.chorus.feedback"; case 854: return "fx.chorus.mix";
	case 900: return "amp.level"; case 901: return "pan"; case 902: return "vendor.odin.amp_velocity";
	case 950: return "drive"; case 951: return "fx.distortion.mix";
	case 970: return "vendor.odin.arp_speed"; case 973: return "vendor.odin.arp_gate";
	case 980: return "vendor.odin.xy_x"; case 982: return "vendor.odin.xy_y";
	case 999: return "vendor.odin.glide"; case 1000: return "output.level";
	}
	return "vendor.odin.destination" + to_string(d);
}
// Odin 2 parameter id -> shared role ("" when none fits).
std::string paramRole(const juce::String &id) {
	using std::to_string;
	const std::string s = id.toStdString();
	auto digitAt = [&](size_t i) { return i < s.size() && s[i] >= '0' && s[i] <= '9' ? s[i] - '0' : -1; };
	auto tail = [&](size_t from) { return s.size() > from ? s.substr(from) : std::string(); };
	if (s.rfind("fil", 0) == 0 && digitAt(3) >= 1 && digitAt(3) <= 3 && s[4] == '_') {
		static const std::pair<const char *, const char *> m[] = {{"freq", "cutoff"}, {"res", "resonance"}, {"gain", "gain"}, {"env", "envamount"},
		                                                          {"vel", "velocity"}, {"kbd", "keytrack"}, {"saturation", "drive"}};
		for (auto &p : m) if (tail(5) == p.first) return "filter." + to_string(digitAt(3)) + "." + p.second;
	}
	if (s.rfind("env", 0) == 0 && digitAt(3) >= 1 && digitAt(3) <= 4 && s[4] == '_') {
		static const char *env[] = {"amp", "filter", "mod", "global"};
		const std::string st = tail(5);
		if (st == "attack" || st == "decay" || st == "sustain" || st == "release") return std::string("env.") + env[digitAt(3) - 1] + "." + st;
	}
	if (s.rfind("osc", 0) == 0 && digitAt(3) >= 1 && digitAt(3) <= 3 && s[4] == '_') {
		static const std::pair<const char *, const char *> m[] = {{"vol", "level"}, {"detune", "detune"}, {"spread", "spread"}, {"position", "position"},
		                                                          {"pulsewidth", "pulsewidth"}, {"oct", "octave"}, {"semi", "semitone"}, {"fine", "fine"}};
		for (auto &p : m) if (tail(5) == p.first) return "osc." + to_string(digitAt(3)) + "." + p.second;
	}
	if (s.rfind("lfo", 0) == 0 && digitAt(3) >= 1 && digitAt(3) <= 4 && tail(4) == "_freq") return "lfo." + to_string(digitAt(3)) + ".rate";
	static const std::pair<const char *, const char *> fixed[] = {
	    {"amp_gain", "amp.level"}, {"amp_pan", "pan"}, {"master", "output.level"}, {"xy_x", "macro.1"}, {"xy_y", "macro.2"},
	    {"modwheel", "performance.modwheel"}, {"pitchbend", "performance.pitchbend"},
	    {"delay_time", "fx.delay.time"}, {"delay_feedback", "fx.delay.feedback"}, {"delay_wet", "fx.delay.mix"},
	    {"phaser_rate", "fx.phaser.rate"}, {"phaser_amount", "fx.phaser.depth"}, {"phaser_freq", "fx.phaser.freq"}, {"phaser_feedback", "fx.phaser.feedback"}, {"phaser_drywet", "fx.phaser.mix"},
	    {"flanger_freq", "fx.flanger.rate"}, {"flanger_amount", "fx.flanger.depth"}, {"flanger_feedback", "fx.flanger.feedback"}, {"flanger_drywet", "fx.flanger.mix"},
	    {"chorus_freq", "fx.chorus.rate"}, {"chorus_amount", "fx.chorus.depth"}, {"chorus_feedback", "fx.chorus.feedback"}, {"chorus_drywet", "fx.chorus.mix"}};
	for (auto &p : fixed) if (s == p.first) return p.second;
	return {};
}

bool isDemoRestricted(const char *category) { return juce::String(category) == "Organ"; }

// DEMO ONLY: the files below stand in for a licence check. They sit in a folder any process of the user can write, so a real plugin must not
// decide ownership or authorization from them; it asks its own licence or activation data.
bool demoPackOwned() {
	return juce::File::getSpecialLocation(juce::File::userApplicationDataDirectory)
	    .getChildFile("Application Support/Odin2/entitlements").getChildFile(kDemoPack).existsAsFile();
}

// DEMO ONLY (spec 6): while this marker file exists, the plugin behaves like one whose licence has expired.
bool demoNeedsAuthorization() {
	return juce::File::getSpecialLocation(juce::File::userApplicationDataDirectory)
	    .getChildFile("Application Support/Odin2/needs-authorization").existsAsFile();
}

std::string idFor(int index) {
	return std::string("factory/") + kFactoryPresets[index].category + "/" + kFactoryPresets[index].name;
}

std::string toJson(const var &v) { return juce::JSON::toString(v, true).toStdString(); }

var presetRecord(int index) {
	const auto &e = kFactoryPresets[index];
	auto *r = new DynamicObject();
	r->setProperty("id", juce::String::fromUTF8(idFor(index).c_str()));
	r->setProperty("name", juce::String(juce::CharPointer_UTF8(e.name)));
	r->setProperty("origin", "factory");
	r->setProperty("available", true);
	juce::Array<var> path;
	path.add(juce::String(juce::CharPointer_UTF8(e.category)));
	juce::Array<var> cats;
	cats.add(var(path));
	r->setProperty("categories", var(cats));
	auto *rights = new DynamicObject();
	if (isDemoRestricted(e.category)) {
		// DEMO ONLY: pretends the Organ category is a paid pack, to exercise rights + entitlement.
		rights->setProperty("level", "restricted");
		rights->setProperty("pack", kDemoPack);
		rights->setProperty("terms", "https://example.com/odin-demo-pack");
		rights->setProperty("acquire", "https://example.com/odin-demo-pack/buy");
		auto *pack = new DynamicObject();
		pack->setProperty("id", kDemoPack);
		pack->setProperty("name", "Demo Organ Pack (fake)");
		r->setProperty("pack", var(pack));
		// DEMO ONLY: a per-preset policy (spec 3.4): this pack may not be captured out of the plugin or shared.
		auto *policy = new DynamicObject();
		policy->setProperty("capture", "deny");
		policy->setProperty("share", "deny");
		r->setProperty("policy", var(policy));
	} else {
		rights->setProperty("level", "free");  // GPLv3 plugin, factory patches ship with the source
	}
	r->setProperty("rights", var(rights));
	const juce::String cat(e.category);
	if (cat == "Arps & Sequences" || cat == "Atmospheres") {
		auto *aud = new DynamicObject();
		aud->setProperty("kind", cat == "Atmospheres" ? "pad" : "sequence");
		aud->setProperty("tempoSync", cat != "Atmospheres");
		aud->setProperty("tailSeconds", cat == "Atmospheres" ? 8 : 2);
		r->setProperty("audition", var(aud));
	}
	return var(r);
}

std::string rightsJsonFor(int index) {
	auto *rights = new DynamicObject();
	if (isDemoRestricted(kFactoryPresets[index].category)) {
		rights->setProperty("level", "restricted");
		rights->setProperty("pack", kDemoPack);
	} else {
		rights->setProperty("level", "free");
	}
	return toJson(var(rights));
}

// Everything derived from the fixed preset list, built once per process.
struct FactoryData {
	std::vector<std::string> records, collections;
	std::unordered_map<std::string, int> indexById;
	std::unordered_map<std::string, std::pair<int, int>> byName;   // preset name -> {how many presets have it, last index}
	std::string packsJson;
	FactoryData() {
		std::map<std::string, std::vector<int>> categories;
		for (int i = 0; i < kFactoryPresetCount; ++i) {
			records.push_back(toJson(presetRecord(i)));
			indexById.emplace(idFor(i), i);
			auto &n = byName[kFactoryPresets[i].name];
			n = {n.first + 1, i};
			categories[kFactoryPresets[i].category].push_back(i);
		}
		for (auto &c : categories) {
			auto *o = new DynamicObject();
			o->setProperty("id", juce::String::fromUTF8(("category/" + c.first).c_str()));
			o->setProperty("name", juce::String(juce::CharPointer_UTF8(c.first.c_str())));
			o->setProperty("kind", "factory");
			juce::Array<var> ids;
			for (int i : c.second) ids.add(juce::String::fromUTF8(idFor(i).c_str()));
			o->setProperty("presetIds", var(ids));
			collections.push_back(toJson(var(o)));
		}
		// DEMO ONLY (spec 7): the fake Organ pack states its rights and policy once, for every preset in it.
		auto *packRights = new DynamicObject();
		packRights->setProperty("level", "restricted");
		packRights->setProperty("pack", kDemoPack);
		packRights->setProperty("acquire", "https://example.com/odin-demo-pack/buy");
		auto *packPolicy = new DynamicObject();
		packPolicy->setProperty("ai", "deny");
		packPolicy->setProperty("training", "deny");
		packPolicy->setProperty("render", "ask");
		auto *demoPack = new DynamicObject();
		demoPack->setProperty("id", kDemoPack);
		demoPack->setProperty("name", "Demo Organ Pack (fake)");
		demoPack->setProperty("rights", var(packRights));
		demoPack->setProperty("policy", var(packPolicy));
		juce::Array<var> packs;
		packs.add(var(demoPack));
		packsJson = toJson(var(packs));
	}
	int indexFor(const std::string &id) const {
		const auto it = indexById.find(id);
		return it == indexById.end() ? -1 : it->second;
	}
};
const FactoryData &factoryData() {
	static const FactoryData d;
	return d;
}

// The parts of the live preset that a user edit changes, as text, so two moments can be compared. Performance controls, the host tempo and the
// version stamps that loading rewrites are left out.
std::map<std::string, std::string> presetSnapshot(const juce::ValueTree &state) {
	std::map<std::string, std::string> out;
	static const char *const sections[] = {"draw", "osc", "fx", "lfo", "misc", "mod"};
	for (int i = 0; i < state.getNumChildren(); ++i) {
		const auto child = state.getChild(i);
		if (child.hasType("PARAM")) {
			const auto id = child["id"].toString();
			if (id != "modwheel" && id != "pitchbend")
				out["p:" + id.toStdString()] = child["value"].toString().toStdString();
			continue;
		}
		for (auto *section : sections) {
			if (!child.hasType(section)) continue;
			for (int p = 0; p < child.getNumProperties(); ++p) {
				const auto name = child.getPropertyName(p).toString();
				if (name == "BPM" || name == "version_minor" || name == "version_patch" || name == "patch_migration_version") continue;
				out[std::string(section) + "." + name.toStdString()] = child.getProperty(child.getPropertyName(p)).toString().toStdString();
			}
		}
	}
	return out;
}

// Runs the job on the JUCE message thread (inline when already there) and waits a bounded time. A job that is still queued when the wait ends
// finishes later without anyone reading its result; it only touches state it holds a share of.
LoadOutcome onMessageThread(const std::function<LoadOutcome()> &job) {
	if (juce::MessageManager::getInstance()->isThisTheMessageThread())
		return job();
	return presetrelay::hopWithTimeout([](std::function<void()> f) { juce::MessageManager::callAsync(std::move(f)); }, job, kHopMs);
}

std::string errorEventBody(const std::string &code, const std::string &message) {
	const std::string prefix = "{\"ok\":false,\"error\":";
	return presetrelay::errorReply(code, message).substr(prefix.size());   // the error object plus the closing brace of the event
}
}  // namespace

// Controller routing for one factory preset (spec 5.6): the mod-matrix rows, read from the preset the way Odin 2 itself reads it.
// Row r: source_row_r -> dest_1_row_r with amount_0_row_r and dest_2_row_r with amount_1_row_r; scale_row_r / amount_2_row_r scale the
// result. Odin applies source * a * |a|, so the share of the target's range moved at full travel is a * |a|.
static var controlsForPreset(OdinAudioProcessor &proc, int index) {
	juce::Array<var> out;
	const auto data = getFactoryPresetBinaryData(kFactoryPresets[index].name);
	if (data.first == nullptr) return var(out);
	juce::MemoryInputStream stream(data.first, (size_t)data.second, false);
	auto tree = juce::ValueTree::readFromStream(stream).createCopy();
	proc.migratePatchForBridge(tree);   // older presets store some values as text; this makes them numbers, as Odin does on load
	// Fixed routings: wired into the instrument, not in the mod matrix. Stored as plain parameters, so a preset can still set their amounts.
	// Marked "fixed": true so a host can tell them from routings the preset author drew in the matrix.
	auto addFixed = [&](const char *source, const juce::String &target, double amount) {
		auto *c = new DynamicObject();
		c->setProperty("source", juce::String(source));
		c->setProperty("target", target);
		c->setProperty("amount", amount);
		c->setProperty("polarity", amount >= 0 ? "up" : "down");
		c->setProperty("fixed", true);
		out.add(var(c));
	};
	for (int i = 0; i < tree.getNumChildren(); ++i) {
		const auto param = tree.getChild(i);
		if (!param.hasType("PARAM")) continue;
		const juce::String id = param["id"].toString();
		const double v = (double)param["value"];
		if (std::abs(v) < 0.0005) continue;
		if (id == "amp_velocity") addFixed("velocity", "amp.level", v);
		else if (id.length() == 8 && id.startsWith("fil") && id.endsWith("_vel")) addFixed("velocity", juce::String("filter.") + id[3] + ".cutoff", v);
		else if (id.length() == 8 && id.startsWith("fil") && id.endsWith("_kbd")) addFixed("vendor.odin.key", juce::String("filter.") + id[3] + ".cutoff", v);
		else if (id.length() == 8 && id.startsWith("fil") && id.endsWith("_env")) addFixed("env.filter", juce::String("filter.") + id[3] + ".cutoff", v);
	}
	{
		const auto misc = tree.getChildWithName("misc");
		const double semis = misc.isValid() ? (double)misc["pitchbend_amount"] : 0.0;
		if (semis > 0.0) {
			auto *c = new DynamicObject();
			c->setProperty("source", "pitchbend");
			c->setProperty("target", "pitch");
			c->setProperty("fixed", true);
			c->setProperty("vendor.odin.semitones", semis);
			out.add(var(c));
		}
	}
	const auto mod = tree.getChildWithName("mod");
	if (!mod.isValid()) return var(out);
	auto num = [&](const juce::String &key) { return (double)mod[key]; };
	for (int r = 0; r < 9; ++r) {
		const int source = (int)num("source_row_" + juce::String(r));
		if (source == 0) continue;
		const int scale = (int)num("scale_row_" + juce::String(r));
		const double scaleAmount = num("amount_2_row_" + juce::String(r));
		for (int d = 1; d <= 2; ++d) {
			const int dest = (int)num("dest_" + juce::String(d) + "_row_" + juce::String(r));
			const double a = num("amount_" + juce::String(d - 1) + "_row_" + juce::String(r));
			if (dest == 0 || std::abs(a) < 0.0005) continue;
			const double effective = juce::jlimit(-1.0, 1.0, a * std::abs(a));
			auto *c = new DynamicObject();
			c->setProperty("source", juce::String(sourceRole(source)));
			c->setProperty("target", juce::String(destRole(dest)));
			c->setProperty("amount", effective);
			c->setProperty("polarity", effective >= 0 ? "up" : "down");
			c->setProperty("vendor.odin.row", r + 1);
			if (scale != 0 && std::abs(scaleAmount) >= 0.0005) {
				c->setProperty("vendor.odin.scaledBy", juce::String(sourceRole(scale)));
				c->setProperty("vendor.odin.scaleAmount", scaleAmount);
			}
			out.add(var(c));
			// A source that scales another (mod wheel scaling an oscillator's modulation of the filter) is a routing of its own: without
			// the wheel the modulation is silent. Listed as a second entry with the scaler as `source`, so "what does the wheel do?" finds it.
			if (scale != 0 && std::abs(scaleAmount) >= 0.0005) {
				auto *s2 = new DynamicObject();
				s2->setProperty("source", juce::String(sourceRole(scale)));
				s2->setProperty("target", juce::String(destRole(dest)));
				s2->setProperty("amount", effective);
				s2->setProperty("polarity", effective >= 0 ? "up" : "down");
				s2->setProperty("mode", "scales");
				s2->setProperty("scales", juce::String(sourceRole(source)));
				s2->setProperty("vendor.odin.row", r + 1);
				out.add(var(s2));
			}
		}
	}
	return var(out);
}

// Lets a hopped job find out that the plugin is gone: the plugin clears `state` under the lock before it dies.
struct PresetRelayAlive {
	std::mutex lock;
	PresetRelayState *state = nullptr;
};

struct PresetRelayState {
	explicit PresetRelayState(OdinAudioProcessor &owner)
	    : proc(owner), alive(std::make_shared<PresetRelayAlive>()),
	      catalog("Odin 2", "com.TheWaveWarden.Odin2", relayConfig().access, relayConfig().loadsPerMinute) {
		alive->state = this;
		authNeeded = demoNeedsAuthorization();
		const auto token = alive;
		const FactoryData &data = factoryData();
		catalog.kind = "instrument";
		catalog.version = "2.4.1";
		catalog.timeoutMs = kTimeoutMs;
		catalog.packsJson = data.packsJson;
		catalog.records = [&data] { return data.records; };
		catalog.collections = [&data] { return data.collections; };
		catalog.revision = [] { return std::string(kRevision); };
		catalog.authorizationJson = [] {
			return demoNeedsAuthorization() ? std::string("{\"state\":\"needed\",\"reason\":\"expired\"}") : std::string("{\"state\":\"ok\"}");
		};
		catalog.entitled = [](const std::vector<std::string> &items) {
			std::map<std::string, std::string> answers;
			const FactoryData &d = factoryData();
			for (std::size_t n = 0; n < items.size() && n < kMaxEntitledItems; ++n) {
				const auto &item = items[n];
				if (item == kDemoPack) {
					answers[item] = demoPackOwned() ? "owned" : "not_owned";
					continue;
				}
				const int i = d.indexFor(item);
				answers[item] = i < 0 ? "unknown" : isDemoRestricted(kFactoryPresets[i].category) && !demoPackOwned() ? "not_owned" : "owned";
			}
			return answers;
		};
		catalog.runLoad = [](const std::function<LoadOutcome()> &job) { return onMessageThread(job); };
		catalog.load = [token](const std::string &id) { return guarded(token, [&](PresetRelayState &s) { return s.loadById(id); }); };
		catalog.idStability = "permanent";   // a factory id is the preset name path, the same on every install and run
		// `current` runs on the message thread for the relay op and on the thread that saves state for the state marker, so it never hops and
		// never waits there: when the state is busy (a load holds it) the marker is left out.
		catalog.current = [token] {
			presetrelay::CurrentPreset c;
			auto read = [&](PresetRelayState &s) { c = s.currentPreset(); };
			if (juce::MessageManager::getInstance()->isThisTheMessageThread())
				guarded(token, [&](PresetRelayState &s) {
					read(s);
					return LoadOutcome::ok();
				});
			else
				tryGuarded(token, read);
			return c;
		};
		catalog.referenceState = [token](const std::string &id) {
			presetrelay::ReferenceState r;
			r.outcome = guarded(token, [&](PresetRelayState &s) { return s.referenceFor(id, r); });
			return r;
		};
	}

	~PresetRelayState() {
		{
			std::lock_guard<std::mutex> g(alive->lock);   // waits for a job that is running now
			alive->state = nullptr;
		}
		catalog.shutdown();
	}

	// Like guarded, but never waits: false when the lock is taken. The state marker is built on the thread that saves state, which must not block.
	template <class F>
	static bool tryGuarded(const std::shared_ptr<PresetRelayAlive> &token, F &&f) {
		std::unique_lock<std::mutex> g(token->lock, std::try_to_lock);
		if (!g.owns_lock() || token->state == nullptr)
			return false;
		f(*token->state);
		return true;
	}

	// Runs f on the live state if the plugin still exists. Holds the lock for the whole call, so the plugin cannot be destroyed under it.
	template <class F>
	static LoadOutcome guarded(const std::shared_ptr<PresetRelayAlive> &token, F &&f) {
		std::lock_guard<std::mutex> g(token->lock);
		if (token->state == nullptr)
			return LoadOutcome::failed("the plugin is closing");
		return f(*token->state);
	}

	OdinAudioProcessor &proc;
	std::shared_ptr<PresetRelayAlive> alive;
	presetrelay::Catalog catalog;
	std::atomic<bool> authNeeded{false};
	std::mutex presetLock;   // guards currentId, loadingId and baseline
	std::string currentId, loadingId;
	std::map<std::string, std::string> baseline;
	bool haveBaseline = false;
	bool baselineKnown = true;   // false when the loaded preset was matched to the catalog by name: edits before that are unknown
	std::mutex customLock;   // one exportState, params or controls build at a time

	// Messages from here on run on the message thread, inside `guarded`.
	LoadOutcome checkAllowed(int index) {
		if (isDemoRestricted(kFactoryPresets[index].category) && !demoPackOwned())
			return LoadOutcome::notEntitled();
		if (demoNeedsAuthorization())
			return LoadOutcome::needsAuthorization("expired");
		return LoadOutcome::ok();
	}

	LoadOutcome loadById(const std::string &id) {
		const int i = factoryData().indexFor(id);
		if (i < 0)
			return LoadOutcome::notFound();
		if (auto denied = checkAllowed(i); denied.kind != LoadOutcome::Ok)
			return denied;
		return loadIndex(i);
	}

	LoadOutcome loadIndex(int index) {
		const auto data = getFactoryPresetBinaryData(kFactoryPresets[index].name);
		if (data.first == nullptr)
			return LoadOutcome::failed("the preset data is missing");
		try {
			juce::MemoryInputStream stream(data.first, (size_t)data.second, false);
			const auto tree = juce::ValueTree::readFromStream(stream);
			if (!tree.isValid())
				return LoadOutcome::failed("the preset data is unreadable");
			{
				std::lock_guard<std::mutex> g(presetLock);
				loadingId = idFor(index);   // the load below reports this id, not a guess from the name
			}
			struct Reset {
				PresetRelayState &s;
				~Reset() {
					std::lock_guard<std::mutex> g(s.presetLock);
					s.loadingId.clear();
				}
			} reset{*this};
			// A factory preset carries no tuning, so it plays in standard tuning, as when a host restores a state without one.
			proc.m_tuning = Tunings::Tuning(Tunings::evenTemperament12NoteScale(), Tunings::tuneNoteTo(60, Tunings::MIDI_0_FREQ * 32.0));
			proc.applyLoadedPatch(tree);
			return LoadOutcome::ok();
		} catch (...) {
			return LoadOutcome::failed("the preset could not be loaded");
		}
	}

	presetrelay::CurrentPreset currentPreset() {
		presetrelay::CurrentPreset c;
		const auto now = presetSnapshot(proc.m_value_tree.copyState());
		std::lock_guard<std::mutex> g(presetLock);
		if (!haveBaseline) {   // nothing was loaded since this instance started: what is there now counts as untouched
			baseline = now;
			haveBaseline = true;
		}
		c.id = currentId;
		c.modified = now != baseline;
		c.modifiedKnown = baselineKnown;
		const int i = factoryData().indexFor(currentId);
		if (i >= 0)
			c.rightsJson = rightsJsonFor(i);
		return c;
	}

	LoadOutcome referenceFor(const std::string &id, presetrelay::ReferenceState &out) {
		const int i = factoryData().indexFor(id);
		if (i < 0)
			return LoadOutcome::notFound();
		if (auto denied = checkAllowed(i); denied.kind != LoadOutcome::Ok)
			return denied;
		// A small pointer to the factory preset (spec 6, Appendix E.1). setStateInformation understands it, so a host's saved patch reopens on this
		// preset without containing it. It carries the id only: no parameters, no program.
		const std::string payload = std::string(kReferenceStateMagic) + id;
		out.stateBase64 = juce::Base64::toBase64(payload.data(), payload.size()).toStdString();
		out.stateKind = "odin2.presetrelay.ref/1";
		return LoadOutcome::ok();
	}

	void postLoadFailed(const std::string &id, const std::string &code, const std::string &message) {
		catalog.events.post("{\"type\":\"loadFailed\",\"id\":\"" + presetrelay::jsonEscape(id) + "\",\"error\":" + errorEventBody(code, message));
	}

	// A saved reference state: loads that factory preset. Anything it cannot load keeps the current preset and is reported as an event. True
	// when the bytes were a reference state, so the XML reader never sees them.
	bool restoreReference(const void *data, int sizeInBytes) {
		const int n = (int)std::strlen(kReferenceStateMagic);
		if (data == nullptr || sizeInBytes <= n || std::memcmp(data, kReferenceStateMagic, (size_t)n) != 0)
			return false;
		const std::string id((const char *)data + n, (size_t)std::min(sizeInBytes - n, 513));
		const int i = factoryData().indexFor(id);
		if (i < 0) {
			postLoadFailed(id, "not_found", "no such preset");
			return true;
		}
		const auto token = alive;
		const LoadOutcome r = onMessageThread([token, i] {
			return guarded(token, [&](PresetRelayState &s) {
				if (auto denied = s.checkAllowed(i); denied.kind != LoadOutcome::Ok)
					return denied;
				return s.loadIndex(i);
			});
		});
		if (r.kind != LoadOutcome::Ok) {
			const char *code = r.kind == LoadOutcome::NeedsAuthorization ? "needs_authorization" : r.kind == LoadOutcome::NotEntitled ? "not_entitled" : r.kind == LoadOutcome::Busy ? "busy" : "failed";
			postLoadFailed(id, code, "the saved preset was not loaded");
		}
		return true;
	}

	// Called at the end of readPatch: remembers what is loaded and tells `events`. A load the relay made itself knows its id; one made from
	// Odin's own browser is matched to the catalog by patch name when that name is unique, and otherwise has no id.
	void patchLoaded(const juce::ValueTree &patch) {
		const juce::String name = patch.getChildWithName("misc")["patch_name"].toString();
		const auto snapshot = presetSnapshot(proc.m_value_tree.copyState());
		std::string id;
		{
			std::lock_guard<std::mutex> g(presetLock);
			id = loadingId;
			baselineKnown = !id.empty();   // only a relay load knows the preset it started from
			if (id.empty() && name.isNotEmpty()) {
				const auto it = factoryData().byName.find(name.toStdString());
				if (it != factoryData().byName.end() && it->second.first == 1)
					id = idFor(it->second.second);
			}
			currentId = id;
			baseline = snapshot;
			haveBaseline = true;
		}
		if (!id.empty())
			catalog.events.post("{\"type\":\"presetChanged\",\"id\":\"" + presetrelay::jsonEscape(id) + "\",\"name\":\"" + presetrelay::jsonEscape(name.substring(0, 64).toStdString()) + "\"}");
	}

	// The factory preset as getStateInformation would return it after a load, built from the preset file without touching the live preset: the
	// init patch overlaid with the preset the way readPatch does, standard tuning, no MIDI mappings of the user.
	bool buildFactoryState(int index, juce::MemoryBlock &out) {
		const auto data = getFactoryPresetBinaryData(kFactoryPresets[index].name);
		if (data.first == nullptr)
			return false;
		juce::MemoryInputStream presetStream(data.first, (size_t)data.second, false);
		auto patch = juce::ValueTree::readFromStream(presetStream).createCopy();
		juce::MemoryInputStream initStream(BinaryData::init_patch_odin, BinaryData::init_patch_odinSize, false);
		auto state = juce::ValueTree::readFromStream(initStream).createCopy();
		if (!patch.isValid() || !state.isValid())
			return false;
		proc.migratePatch(patch);
		proc.migratePatch(state);
		static const char *const sections[] = {"draw", "osc", "fx", "lfo", "misc", "mod"};
		for (auto *section : sections) {
			auto to = state.getChildWithName(section);
			const auto from = patch.getChildWithName(section);
			if (!to.isValid() || !from.isValid()) continue;
			for (int p = 0; p < from.getNumProperties(); ++p) {
				const auto name = from.getPropertyName(p);
				to.setProperty(name, from.getProperty(name), nullptr);
			}
		}
		for (int i = 0; i < patch.getNumChildren(); ++i) {
			const auto from = patch.getChild(i);
			if (from.getNumProperties() != 2) continue;   // a parameter has a name and a value
			const juce::String id = from.getProperty(from.getPropertyName(0)).toString();
			if (!proc.checkLoadParameter(id)) continue;
			auto *parameter = proc.m_value_tree.getParameter(id);
			if (parameter == nullptr) continue;
			auto to = state.getChildWithProperty(juce::Identifier("id"), id);
			if (!to.isValid()) continue;
			// the value the live parameter would hold: clamped and stepped by its own range, as setting it does
			const float value = parameter->convertFrom0to1(juce::jlimit(0.0f, 1.0f, parameter->convertTo0to1((float)(double)from.getProperty(from.getPropertyName(1)))));
			to.setProperty("value", (double)value, nullptr);
		}
		const std::unique_ptr<juce::XmlElement> xml(state.createXml());
		if (xml == nullptr)
			return false;
		proc.copyXmlToBinary(*xml, out);
		return true;
	}

	bool shares(presetrelay::Access level) const { return catalog.isEnabled() && presetrelay::atLeast(catalog.access(), level); }

	std::string exportReply(const std::string &request) {
		std::string id;
		if (presetrelay::mini::readText(request, "id", id) != presetrelay::mini::Presence::ok || id.empty() || id.size() > 512 || id.find('\0') != std::string::npos)
			return presetrelay::errorReply("bad_request", "exportState needs an id of 1 to 512 bytes");
		const int i = factoryData().indexFor(id);
		if (i < 0)
			return presetrelay::errorReply("not_found", "no such preset");
		const bool restricted = isDemoRestricted(kFactoryPresets[i].category);
		if (restricted && !demoPackOwned())
			return presetrelay::errorReply("not_entitled", "the pack is not owned");
		if (demoNeedsAuthorization())
			return presetrelay::errorReply("needs_authorization", "open the plugin to authorize it", 0, "expired");
		if (restricted)
			return presetrelay::errorReply("denied", "this preset's policy does not allow capture");
		juce::MemoryBlock state;
		{
			std::lock_guard<std::mutex> g(customLock);
			if (!buildFactoryState(i, state))
				return presetrelay::errorReply("failed", "could not build the state");
		}
		auto *res = new DynamicObject();
		var out(res);
		res->setProperty("ok", true);
		res->setProperty("stateKind", "au.fullState/juce-getStateInformation");
		res->setProperty("state", juce::Base64::toBase64(state.getData(), state.getSize()));
		return toJson(out);
	}

	std::string paramsReply() {
		std::lock_guard<std::mutex> g(customLock);
		auto *res = new DynamicObject();
		var out(res);
		res->setProperty("ok", true);
		juce::Array<var> parameters;
		for (auto *p : proc.getParameters()) {
			auto *pid = dynamic_cast<juce::AudioProcessorParameterWithID *>(p);
			if (!pid) continue;
			auto *o = new DynamicObject();
			o->setProperty("id", pid->paramID);
			o->setProperty("name", pid->getName(100));
			o->setProperty("section", pid->paramID.upToFirstOccurrenceOf("_", false, false));
			const auto role = paramRole(pid->paramID);
			if (!role.empty()) o->setProperty("role", juce::String(role));
			if (pid->getLabel().isNotEmpty()) o->setProperty("unit", pid->getLabel());
			if (auto *rp = dynamic_cast<juce::RangedAudioParameter *>(p)) {
				const auto range = rp->getNormalisableRange();
				o->setProperty("min", range.start);
				o->setProperty("max", range.end);
				o->setProperty("default", rp->convertFrom0to1(rp->getDefaultValue()));
				if (range.interval > 0) o->setProperty("step", range.interval);
			}
			parameters.add(var(o));
		}
		res->setProperty("parameters", var(parameters));
		juce::Array<var> macros;
		macros.add("xy_x");
		macros.add("xy_y");
		res->setProperty("macros", var(macros));
		return toJson(out);
	}

	// What the catalog leaves out: the plugin's identity and the ops it handles itself.
	std::string completeHello(const std::string &reply) {
		var v = juce::JSON::parse(juce::String::fromUTF8(reply.c_str()));
		auto *obj = v.getDynamicObject();
		if (obj == nullptr || !(bool)v["ok"])
			return reply;
		if (auto *plugin = v["plugin"].getDynamicObject()) {
			auto *au = new DynamicObject();
			au->setProperty("type", "aumu");
			au->setProperty("subtype", "ODIN");
			au->setProperty("manufacturer", "WAWA");
			auto *identity = new DynamicObject();
			identity->setProperty("au", var(au));
			plugin->setProperty("identity", var(identity));
		}
		if (auto *ops = v["ops"].getArray()) {
			if (shares(presetrelay::Access::insight)) ops->add("params");
			if (shares(presetrelay::Access::open)) ops->add("exportState");
		}
		return toJson(v);
	}

	// Controller routing is part of the full record only (it needs the preset parsed), not of every row of `list`.
	std::string completeGet(const std::string &request, const std::string &reply) {
		std::string id;
		presetrelay::mini::readText(request, "id", id);
		const int i = factoryData().indexFor(id);
		var v = juce::JSON::parse(juce::String::fromUTF8(reply.c_str()));
		auto *record = v["preset"].getDynamicObject();
		if (i < 0 || record == nullptr)
			return reply;
		{
			std::lock_guard<std::mutex> g(customLock);
			record->setProperty("controls", controlsForPreset(proc, i));
		}
		return toJson(v);
	}

	std::string handle(const std::string &request) {
		try {
			// DEMO (spec 6): authorization is plugin-wide, so every instance reports a change in its own `events`; this instance notices the marker file appear or disappear.
			const bool needed = demoNeedsAuthorization();
			if (authNeeded.exchange(needed) != needed)
				catalog.events.post(std::string("{\"type\":\"authorizationChanged\",\"state\":\"") + (needed ? "needed" : "ok") + "\"}");

			std::string op;
			const bool wellFormed = request.size() <= presetrelay::kMaxRequestBytes && presetrelay::mini::isJsonObject(request) &&
			                        presetrelay::mini::readText(request, "op", op) == presetrelay::mini::Presence::ok;
			if (wellFormed && op == "exportState" && shares(presetrelay::Access::open))
				return exportReply(request);
			if (wellFormed && op == "params" && shares(presetrelay::Access::insight))
				return paramsReply();
			std::string reply = catalog.handleRequest(request);
			if (wellFormed && op == "hello")
				return completeHello(reply);
			if (wellFormed && op == "get" && shares(presetrelay::Access::insight))
				return completeGet(request, reply);
			return reply;
		} catch (...) {
			return presetrelay::errorReply("failed", "internal error");
		}
	}
};

PresetRelayState &OdinAudioProcessor::relay() {
	std::call_once(m_relay_once, [this] { m_relay = std::make_shared<PresetRelayState>(*this); });
	return *m_relay;
}

std::string OdinAudioProcessor::stateMarkerJson() {
	return relay().catalog.stateMarkerJson();
}

// Same any-thread, non-blocking rules as stateMarkerJson; empty when no catalog preset is known (a browser load whose patch name is not unique has no id).
std::string OdinAudioProcessor::currentPresetName() {
	return relay().catalog.currentPresetName();
}

std::string OdinAudioProcessor::handleRequest(const std::string &requestJson) {
	return relay().handle(requestJson);
}

void OdinAudioProcessor::connectorPatchLoaded(const juce::ValueTree &patch) {
	relay().patchLoaded(patch);
}

bool OdinAudioProcessor::connectorRestoreReference(const void *data, int sizeInBytes) {
	return relay().restoreReference(data, sizeInBytes);
}
