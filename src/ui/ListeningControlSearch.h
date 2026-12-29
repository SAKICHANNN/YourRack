#pragma once
#include "audio/IntuitiveKernel.h"
#include "audio/TransparentToneKernel.h"
#include <juce_core/juce_core.h>
#include <algorithm>
#include <array>
#include <string_view>
#include <utility>
#include <vector>

namespace aura
{
struct ListeningControlMatch
{
    struct Option { juce::String id, label, request; };
    juce::String hint, target;
    std::vector<Option> options;
};

// A listening request is a navigation hint, never an EQ prescription.
// Match the whole phrase so a negation or an extra constraint cannot be
// silently dropped. Keep these separate from substring-based plugin aliases.
struct ListeningRequest
{
    const char* control;
    bool raise;
    const char* purpose;
    std::string_view phrases;
    juce::String action() const { return juce::String::fromUTF8(raise ? "上推" : "下拉"); }
};
inline constexpr ListeningRequest listeningRequests[] = {
    {"weight", false, "减轻底鼓和贝斯的分量", "|轰头|低音轰头|低频轰头|低音太多|低频太多|低音太重|低频太重|低音太轰|低频太轰|boomy bass|too much bass|less bass|"},
    {"weight", true, "增加底鼓和贝斯的分量", "|低音太少|低音不够|低频不足|低频不够|低音太轻|低音多一点|more bass|weak bass|not enough bass|"},
    {"extension", false, "减轻极低频的隆隆声", "|低频隆隆声|低频轰鸣|低频嗡嗡响|低频隆隆响|bass rumble|too much sub bass|"},
    {"extension", true, "加强录音里已有的超低频", "|低音下潜不够|低频下潜不足|下潜不够|低频再深一点|deeper bass|more sub bass|"},
    {"body", true, "增加人声和乐器的厚度", "|声音太薄|声音单薄|人声太薄|人声单薄|人声不够厚|人声薄|thin vocals|thin sound|fuller vocals|"},
    {"body", false, "减轻中低频的闷胀感", "|人声太厚|声音闷胀|中低频浑浊|中低频太厚|低频浑浊|muddy bass|muddy low mids|"},
    {"brightness", false, "让高音柔和些", "|高频太亮|高音太亮|太刺耳|高音刺耳|高频刺耳|声音太亮|高频太多|too bright|harsh treble|less treble|"},
    {"brightness", true, "提亮高频，留意齿音", "|声音太闷|声音发闷|高音不够|高频不够|高频太暗|声音太暗|too dark|dull sound|more treble|"},
    {"air", true, "提亮高频尾音，也可能带出底噪", "|缺少空气感|空气感不足|空气感不够|多一点空气感|more air|more sparkle|"},
    {"warmth", true, "增加低中频的暖意", "|声音太冷|听起来太冷|声音偏冷|想要暖一点|warmer sound|too cold|"},
    {"presence", true, "让人声和主奏更突出", "|人声听不清|听不清人声|人声不清楚|人声不清|人声太远|人声靠后|人声太靠后|人声被盖住|人声不突出|人声近一点|vocals too quiet|buried vocals|recessed vocals|clearer vocals|"},
    {"presence", false, "让人声和主奏稍微退后", "|人声太近|人声太靠前|人声太突出|人声太冲|vocals too forward|vocals too loud|"},
    {"width", true, "展开左右声场，单声道除外", "|声场太窄|声场不够宽|声场窄|声场宽一点|左右太窄|wider soundstage|narrow soundstage|too narrow|"},
    {"width", false, "收窄左右声场", "|声场太宽|左右太散|声场收窄|too wide|narrower soundstage|"},
    {"depth", true, "增加远处反射和尾音", "|纵深不够|纵深不足|声场太平|声场没纵深|声场太浅|more depth|flat soundstage|"},
    {"tightness", true, "减轻低音拖尾，突出起音", "|低频拖尾|低频太松|低音拖尾|低音拖沓|低频松散|loose bass|tighter bass|"},
    {"punch", true, "突出鼓点的起音", "|鼓点太软|底鼓没劲|鼓点没劲|鼓点不够有力|more punch|weak kick|"},
    {"separation", true, "减轻声部之间的拥挤感", "|乐器糊在一起|乐器分不开|声音糊成一团|分离度不够|poor separation|instruments blend together|"},
    {"silk", true, "柔化高频的短促边缘", "|高频毛刺|高音毛刺|镲片刺耳|齿音太重|齿音太多|harsh cymbals|too sibilant|"},
    {"ambience", true, "增加弥散的尾音", "|声音太干|太干了|人声太干|缺少氛围感|too dry|more ambience|"}
};
inline juce::String listeningPhrase(const juce::String& text)
{
    if (text.isEmpty() || text.length()>80 || text.containsChar('|')) return {};
    auto words = juce::StringArray::fromTokens(text.trim().trimCharactersAtEnd(juce::String::fromUTF8("。！？.!?")),
        juce::String::fromUTF8(" \t\r\n　 "), {});
    words.removeEmptyStrings();
    return words.joinIntoString(" ").toLowerCase();
}
inline const ListeningRequest* listeningRequest(const juce::String& text)
{
    const auto lower = listeningPhrase(text);
    if (lower.isEmpty()) return nullptr;
    const auto key = ("|" + lower + "|").toStdString();
    for (const auto& request : listeningRequests)
        if (request.phrases.find(key)!=std::string_view::npos) return &request;
    return nullptr;
}

// A new, stopped rack may receive a destination, never the search box's
// free text, an effect chosen by name or a suggested parameter value.
inline ListeningControlMatch::Option draftListeningTarget(const juce::String& token)
{
    if (token.isEmpty() || token.length() > 80 || token.containsChar(0)) return {};
    const auto* phrase = listeningRequest(token);
    if (phrase && listeningPhrase(token) != token) return {};
    const auto id = phrase ? juce::String(phrase->control) : token;
    for (const auto& control : IntuitiveKernel::descriptors())
        if (id == control.id) return {id, {}, phrase ? token : juce::String{}};
    return {};
}

// A noun alone says nothing about which way to move a fader. Offer a
// small set of explicit follow-ups, each resolved by the same phrase table.
struct ListeningTopic
{
    std::string_view names;
    std::array<const char*, 3> questions;
};
inline constexpr ListeningTopic listeningTopics[]{
    {"|人声|嗓音|歌声|", {"人声听不清", "人声太近", "人声太薄"}},
    {"|低音|低频|贝斯|", {"低音轰头", "低音不够", "低频拖尾"}},
    {"|高音|高频|", {"高音刺耳", "高音不够", "高频毛刺"}},
    {"|声场|空间|音场|", {"声场太窄", "声场太宽", "纵深不够"}},
    {"|声音|音色|听感|", {"声音太冷", "声音太闷", "声音太干"}},
    {"|鼓|鼓点|底鼓|", {"鼓点太软", "低音轰头", "低频拖尾"}},
    {"|乐器|编曲|", {"乐器分不开", "声音太薄", "镲片刺耳"}},
    {"|低频下潜|超低频|", {"下潜不够", "低频隆隆声", "低频浑浊"}},
    {"|vocal|vocals|voice|", {"buried vocals", "vocals too loud", "thin vocals"}},
    {"|bass|low end|", {"boomy bass", "weak bass", "loose bass"}},
    {"|treble|highs|", {"too bright", "too dark", "more air"}},
    {"|soundstage|stage|", {"too narrow", "too wide", "more depth"}}
};
inline const ListeningTopic* listeningTopic(const juce::String& text)
{
    const auto lower = listeningPhrase(text);
    if (lower.isEmpty()) return nullptr;
    const auto key = ("|" + lower + "|").toStdString();
    for (const auto& topic : listeningTopics)
        if (topic.names.find(key) != std::string_view::npos) return &topic;
    return nullptr;
}
// The library prefers Tone where both effects can help. The rack must
// include every installed alternative, always without a direction until
// the listener has chosen a specific question.
struct ListeningTopicMatch
{
    ListeningControlMatch controls;
    std::array<bool, 3> available{};
};
inline ListeningTopicMatch matchListeningTopic(const ListeningTopic& topic, const juce::String& builtin, bool library)
{
    ListeningTopicMatch result;
    const bool tone = builtin == "intuitive-tone";
    if (!tone && builtin != "intuitive-voicing") return result;
    auto& match = result.controls;
    juce::StringArray phrases, labels;
    const auto& bands = TransparentToneKernel::descriptors();
    for (size_t i = 0; i < topic.questions.size(); ++i)
    {
        const auto phrase = juce::String::fromUTF8(topic.questions[i]);
        const auto* request = listeningRequest(phrase);
        if (!request) continue;
        const auto wanted = [&](const auto& d) { return std::string_view(d.id) == request->control; };
        if (library && !tone && std::any_of(bands.begin(), bands.end(), wanted)) continue;
        const auto include = [&](const auto& descriptors)
        {
            const auto it = std::find_if(descriptors.begin(), descriptors.end(), wanted);
            if (it == descriptors.end()) return;
            result.available[i] = true;
            phrases.add(phrase);
            const auto name = juce::String::fromUTF8(it->zh);
            if (labels.contains(name)) return;
            labels.add(name);
            match.options.push_back({it->id, name + " / " + juce::String::fromUTF8(it->en), {}});
        };
        if (tone) include(bands);
        else include(IntuitiveKernel::descriptors());
    }
    if (match.options.size() == 1) match.target = match.options.front().id;
    if (!labels.isEmpty())
        match.hint = phrases.joinIntoString(" / ") + juce::String::fromUTF8("  ·  ")
            + labels.joinIntoString(juce::String::fromUTF8("、"));
    return result;
}
inline ListeningControlMatch listeningSuggestion(const juce::String& builtin, const ListeningRequest& request)
{
    const auto resolve = [&](const auto& descriptors) -> ListeningControlMatch
    {
        for (const auto& control : descriptors)
        {
            if (std::string_view(control.id) != request.control) continue;
            const auto label = request.action() + juce::String::fromUTF8("「") + juce::String::fromUTF8(control.zh)
                + juce::String::fromUTF8("」");
            return {juce::String::fromUTF8("试着") + label + juce::String::fromUTF8(" · ")
                + juce::String::fromUTF8(request.purpose), control.id, {{control.id,label}}};
        }
        return {};
    };
    if (builtin == "intuitive-tone") return resolve(TransparentToneKernel::descriptors());
    if (builtin == "intuitive-voicing") return resolve(IntuitiveKernel::descriptors());
    return {};
}

// The picker can jump only when a single control wins. The rack can also
// present each alternative as a separate, explicitly selectable result.
inline ListeningControlMatch matchListeningControls(const juce::String& builtin, const juce::StringArray& words)
{
    if (words.isEmpty() || (builtin != "intuitive-voicing" && builtin != "intuitive-tone")) return {};
    const auto phrase = words.joinIntoString(" ");
    if (const auto* request = listeningRequest(phrase))
    {
        auto match = listeningSuggestion(builtin, *request);
        if (match.options.size() == 1) match.options.front().request = listeningPhrase(phrase);
        return match;
    }
    std::vector<ListeningControlMatch::Option> exact, shared, alternatives;
    std::vector<bool> seen(size_t(words.size()), false);
    juce::StringArray names;
    int count = 0;
    const auto scan = [&](const auto& descriptors)
    {
        for (const auto& control : descriptors)
        {
            const auto id = juce::String::fromUTF8(control.id), zh = juce::String::fromUTF8(control.zh),
                en = juce::String::fromUTF8(control.en);
            const auto text = id + " " + zh + " " + en + " " + juce::String::fromUTF8(control.aliases);
            int hits = 0;
            for (int i = 0; i < words.size(); ++i)
                if (text.containsIgnoreCase(words[i])) { seen[size_t(i)] = true; ++hits; }
            if (!hits) continue;
            const auto name = zh + " / " + en;
            if (names.size() < 2) names.add(name);
            ++count;
            if (zh == phrase || en.equalsIgnoreCase(phrase) || id.equalsIgnoreCase(phrase))
                exact.push_back({id, name});
            else if (hits == words.size()) shared.push_back({id, name});
            else alternatives.push_back({id, name});
        }
    };
    if (builtin == "intuitive-voicing") scan(IntuitiveKernel::descriptors());
    else scan(TransparentToneKernel::descriptors());
    if (names.isEmpty()) return {};

    ListeningControlMatch result;
    if (!exact.empty()) result.options = std::move(exact);
    else if (!shared.empty()) result.options = std::move(shared);
    // "Bass Weight" stays one fader. "Warmth Air" may name two, but
    // a phrase with an unknown word must not silently drop that word.
    else if (std::all_of(seen.begin(), seen.end(), [](bool found) { return found; }))
        result.options = std::move(alternatives);
    if (result.options.size() == 1)
    {
        const auto& best = result.options.front();
        result.target = best.id;
        names.removeString(best.label);
        names.insert(0, best.label);
        if (names.size() > 2) names.remove(2);
    }
    result.hint = juce::String::fromUTF8("控制：") + names.joinIntoString(juce::String::fromUTF8(" · "));
    if (count > names.size()) result.hint << juce::String::fromUTF8(" · 另 ") << count - names.size() << juce::String::fromUTF8(" 项");
    return result;
}
}
