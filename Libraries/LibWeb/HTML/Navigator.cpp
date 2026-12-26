/*
 * Copyright (c) 2022, Andrew Kaster <akaster@serenityos.org>
 * Copyright (c) 2022, Linus Groh <linusg@serenityos.org>
 * Copyright (c) 2024, Jamie Mansfield <jmansfield@cadixdev.org>
 * Copyright (c) 2025, Jelle Raaijmakers <jelle@ladybird.org>
 *
 * SPDX-License-Identifier: BSD-2-Clause
 */

#include <LibCore/System.h>
#include <LibFetch/Loader/LoaderConfig.h>
#include <LibWeb/Fetch/Fetching/ClientContextSnapshots.h>
#include <LibWeb/HTML/Scripting/Environments.h>
#include <LibWeb/Loader/ResourceLoader.h>
#include <LibWebCommon/Loader/UserAgent.h>

namespace Web::HTML {

extern "C" {

// Called by Bindings/Rust/src/html/navigator_mixins.rs.
void web_html_environment_default_user_agent_value(EnvironmentSettingsObject*, void* context, void (*on_value)(void*, ReadonlyBytes));
void web_html_default_platform(void* context, void (*on_value)(void*, ReadonlyBytes));
void web_html_preferred_languages(void* context, void (*on_language)(void*, ReadonlyBytes));
bool web_html_global_privacy_control_enabled();
u32 web_html_hardware_concurrency();
u64 web_html_physical_memory_bytes();

// Called by Bindings/Rust/src/fingerprint.rs.
u64 web_html_fingerprint_token(EnvironmentSettingsObject*);
}

void web_html_environment_default_user_agent_value(EnvironmentSettingsObject* settings, void* context, void (*on_value)(void*, ReadonlyBytes))
{
    auto user_agent = Fetch::Fetching::environment_default_user_agent_value(current_loader_config()->config, *settings);
    on_value(context, user_agent.bytes());
}

void web_html_default_platform(void* context, void (*on_value)(void*, ReadonlyBytes))
{
    on_value(context, default_platform.bytes());
}

void web_html_preferred_languages(void* context, void (*on_language)(void*, ReadonlyBytes))
{
    auto loader_config = current_loader_config();
    for (auto const& preferred_language : loader_config->config.preferred_languages)
        on_language(context, preferred_language.bytes());
}

bool web_html_global_privacy_control_enabled()
{
    return current_loader_config()->config.enable_global_privacy_control;
}

u32 web_html_hardware_concurrency()
{
    return Core::System::hardware_concurrency();
}

u64 web_html_physical_memory_bytes()
{
    return Core::System::physical_memory_bytes();
}

u64 web_html_fingerprint_token(EnvironmentSettingsObject* settings)
{
    auto loader_config = current_loader_config();
    auto const& config = loader_config->config;
    if (config.fingerprint_secret == 0)
        return 0;

    // NB: Frames and workers get the values of the page that they belong to.
    auto origin = settings->top_level_origin().value_or_lazy_evaluated([&] { return settings->origin(); });
    String site;
    if (!origin.is_opaque()) {
        auto host = origin.host().serialize();
        site = origin.host().registrable_domain().value_or(host);
        auto is_below = [](StringView name, StringView parent) {
            return name == parent || (name.ends_with(parent) && name.substring_view(0, name.length() - parent.length()).ends_with('.'));
        };
        for (auto const& exception : config.fingerprint_exceptions) {
            // NB: The exceptions are hosts and a site is a registrable domain, so one below the other is enough.
            if (is_below(site, exception) || is_below(exception, site))
                return 0;
        }
    }

    // FNV-1a, whose result the finalizer of splitmix64 spreads over all bits.
    u64 token = config.fingerprint_secret ^ 0xcbf29ce484222325ull;
    for (auto byte : site.bytes())
        token = (token ^ byte) * 0x100000001b3ull;
    token = (token ^ (token >> 30)) * 0xbf58476d1ce4e5b9ull;
    token = (token ^ (token >> 27)) * 0x94d049bb133111ebull;
    token ^= token >> 31;
    return token ? token : 1;
}

}
