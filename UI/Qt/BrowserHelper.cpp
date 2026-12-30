/*
 * Copyright (c) 2026, The Browser developers
 *
 * SPDX-License-Identifier: BSD-2-Clause
 */

// Ladybird's engine as a helper of The Browser (engines/protocol.rs there): one JSON message per line on
// standard input and output. Every tab is a bare window holding Ladybird's page widget, shown in the
// browser's own compositor (on macOS: BrowserHelperMac.mm). No Ladybird toolbar, tabs or windows.
//
// usage: browser-ladybird DATA_DIR|--private LISTS_DIR TEMP_DIR UPLOADS_DIR

#include <LibCore/Directory.h>
#include <LibCore/StandardPaths.h>
#include <LibCore/System.h>
#include <LibFileSystem/FileSystem.h>
#include <LibGfx/ImageFormats/PNGWriter.h>
#include <LibMain/Main.h>
#include <LibURL/Parser.h>
#include <LibWebView/Utilities.h>
#include <LibWebView/Settings.h>
#include <UI/Qt/Application.h>
#include <UI/Qt/ChromeStyle.h>
#include <UI/Qt/HubConnection.h>
#include <UI/Qt/RemoteDownloads.h>
#include <UI/Qt/StringUtils.h>
#include <UI/Qt/WebContentView.h>
#if defined(AK_OS_LINUX)
#    include <UI/Qt/WindowScreenObserver.h>
#endif
#ifdef AK_OS_MACOS
#    include <UI/Qt/BrowserHelperMac.h>
#    include <UI/Qt/PageHost.h>
#endif

#include <QJsonArray>
#include <QJsonDocument>
#include <QJsonObject>
#include <QRandomGenerator>
#include <QSocketNotifier>
#include <QVBoxLayout>

#include <fcntl.h>
#include <signal.h>
#include <unistd.h>

namespace {

// To the browser. Everything else that is printed, also by pages, goes to the log: it must never pass
// for a message of ours.
int s_browser = -1;

void send(QString const& kind, QJsonValue const& value)
{
    auto line = QJsonDocument(QJsonObject { { kind, value } }).toJson(QJsonDocument::Compact) + '\n';
    for (qsizetype written = 0; written < line.size();) {
        auto n = ::write(s_browser, line.constData() + written, line.size() - written);
        if (n <= 0)
            return;
        written += n;
    }
}

QString text(StringView view)
{
    return QString::fromUtf8(view.characters_without_null_termination(), static_cast<qsizetype>(view.length()));
}

struct Tab {
    QWidget window;
    Ladybird::WebContentView* view { nullptr };
    QString url;
    QString title;
    bool loading { false };
    bool back { false };
    bool forward { false };
    qsizetype blocked { 0 };
    // Questions the page waits on, by the number the browser knows them by.
    Function<void(Optional<QString>)> answer;
    Function<void(QStringList const&)> files;
    u64 asked { 0 };
};

class Downloads : public Ladybird::RemoteDownloadsObserver {
    virtual void download_added(Ladybird::RemoteDownloads::Download const& download) override { tell(download); }
    virtual void download_updated(Ladybird::RemoteDownloads::Download const& download) override { tell(download); }

    static void tell(Ladybird::RemoteDownloads::Download const& download)
    {
        using Status = WebView::FileDownloader::DownloadStatus;
        auto state = download.status == Status::Completed ? "done"
            : download.status == Status::Canceled      ? "cancelled"
            : download.status == Status::Failed        ? "failed"
                                                       : "running";
        send("Download", QJsonObject {
                             { "id", static_cast<qint64>(download.id) },
                             { "path", text(download.destination.string()) },
                             { "received", static_cast<qint64>(download.downloaded_size) },
                             { "total", download.total_size.has_value() ? QJsonValue(static_cast<qint64>(*download.total_size)) : QJsonValue() },
                             { "state", state },
                         });
    }
};

class Helper {
public:
    Helper(Ladybird::Application& app, WebView::IsPrivate is_private)
        : m_app(app)
        , m_private(is_private)
    {
        m_app.on_helper_new_tab = [this](Optional<URL::URL> url, Optional<u64> view_id, bool behind) {
            // The browser does not say which tab asked, so the one on screen did.
            if (view_id.has_value())
                adopt(*view_id, behind);
            else if (url.has_value())
                new_tab(text(url->serialize()), behind);
        };
    }

    void receive(QByteArray const& line)
    {
        auto document = QJsonDocument::fromJson(line);
        if (!document.isObject()) {
            if (line.trimmed() == "\"Quit\"")
                QCoreApplication::exit(0);
            // The browser wants to know whether this thread still does anything.
            else if (line.trimmed() == "\"Ping\"")
                send("Pong", QJsonValue::Null);
            return;
        }
        auto object = document.object();
        if (object.isEmpty())
            return;
        auto kind = object.begin().key();
        auto value = object.begin().value();
        auto list = value.toArray();
        auto id = static_cast<u64>((value.isArray() ? list.at(0) : value).toDouble());

        if (kind == "Dark") {
            auto appearance = Ladybird::Application::settings().appearance();
            appearance.website_color_scheme = value.toBool() ? WebView::ThemePreference::Dark : WebView::ThemePreference::Light;
            Ladybird::Application::settings().set_appearance(appearance);
            return;
        }
        if (kind == "Trackers") {
            block(value.toObject());
            return;
        }
        if (kind == "Fingerprinting") {
            // Another secret in each run, so that no site knows this computer again after a restart.
            static auto const secret = QRandomGenerator::system()->generate64() | 1;
            auto rules = value.toObject();
            Vector<String> exceptions;
            for (auto site : rules.value("allowed").toArray())
                exceptions.append(ak_string_from_qstring(site.toString()));
            Ladybird::HubConnection::the().async_set_fingerprint_protection(rules.value("resist").toBool() ? secret : 0, move(exceptions));
            return;
        }
        if (kind == "CancelDownload") {
            Ladybird::RemoteDownloads::the().cancel_download(id);
            return;
        }
        if (kind == "Answered" || kind == "Files") {
            auto reply = value.toObject();
            auto it = m_tabs.find(static_cast<u64>(reply.value("view").toDouble()));
            if (it == m_tabs.end() || static_cast<u64>(reply.value("id").toDouble()) != it->second->asked)
                return;
            auto& tab = *it->second;
            if (kind == "Answered") {
                if (auto answer = std::exchange(tab.answer, nullptr))
                    answer(reply.value("text").isString() ? Optional<QString> { reply.value("text").toString() } : Optional<QString> {});
            } else if (auto files = std::exchange(tab.files, nullptr)) {
                QStringList paths;
                for (auto path : reply.value("paths").toArray())
                    paths << path.toString();
                files(paths);
            }
            return;
        }
        if (kind == "Open") {
            open(id);
            return;
        }
#ifdef AK_OS_MACOS
        if (kind == "Place" || kind == "Input") {
            auto of = value.toObject();
            auto it = m_tabs.find(static_cast<u64>(of.value("view").toDouble()));
            if (it == m_tabs.end())
                return;
            if (kind == "Place")
                Ladybird::BrowserHelperMac::place(it->second->window, of);
            else
                Ladybird::BrowserHelperMac::input(*it->second->view, of.value("input"));
            return;
        }
#endif
        auto it = m_tabs.find(id);
        if (it == m_tabs.end())
            return;
        auto& tab = *it->second;
        auto& view = *tab.view;

        if (kind == "Navigate") {
            auto address = list.at(1).toString().toUtf8();
            if (auto url = URL::Parser::basic_parse(StringView { address.constData(), static_cast<size_t>(address.size()) }); url.has_value()) {
                view.load(*url);
                tab.window.show();
            }
        } else if (kind == "Back") {
            view.traverse_the_history_by_delta(-1);
        } else if (kind == "Forward") {
            view.traverse_the_history_by_delta(1);
        } else if (kind == "Reload") {
            view.reload();
        } else if (kind == "Zoom") {
            view.reset_zoom();
            auto steps = qRound((list.at(1).toDouble() - 1.0) / 0.1);
            for (int i = 0; i < qAbs(steps); ++i)
                steps > 0 ? view.zoom_in() : view.zoom_out();
        } else if (kind == "Visible") {
            view.set_system_visibility_state(list.at(1).toBool() ? Web::HTML::VisibilityState::Visible : Web::HTML::VisibilityState::Hidden);
        } else if (kind == "Close") {
            m_tabs.erase(it);
        }
    }

#ifdef AK_OS_MACOS
    void layer(QWidget const& view, u32 context_id)
    {
        for (auto const& [id, tab] : m_tabs) {
            if (tab->view == &view)
                send("Layer", QJsonArray { static_cast<qint64>(id), static_cast<qint64>(context_id) });
        }
    }
#endif

private:
    // The browser's switch for tracker blocking, and the sites the user lets through.
    void block(QJsonObject const& rules)
    {
        auto& settings = Ladybird::Application::settings();
        settings.set_content_blocker_enabled(rules.value("on").toBool());
        QStringList allowed;
        for (auto site : rules.value("allowed").toArray())
            allowed << site.toString();
        Vector<String> before;
        for (auto const& site : settings.content_blocker_disabled_sites())
            before.append(site);
        for (auto const& site : before) {
            if (!allowed.contains(text(site.bytes_as_string_view())))
                (void)settings.set_content_blocker_enabled_for_site(site.bytes_as_string_view(), true);
        }
        for (auto const& site : allowed) {
            auto utf8 = site.toUtf8();
            (void)settings.set_content_blocker_enabled_for_site(StringView { utf8.constData(), static_cast<size_t>(utf8.size()) }, false);
        }
    }

    Ladybird::WebContentViewInitialState initial_state() const
    {
        Ladybird::WebContentViewInitialState state;
        state.is_private = m_private;
        return state;
    }

    void open(u64 id)
    {
        auto tab = std::make_unique<Tab>();
        auto* raw = tab.get();
        // The window's app id, by which the browser knows which tab it is.
        QGuiApplication::setDesktopFileName(QStringLiteral("browser-view-%1").arg(id));
        tab->window.setWindowFlag(Qt::FramelessWindowHint);
#ifdef AK_OS_MACOS
        // As if it were on screen, for the page and for Qt.
        tab->window.setAttribute(Qt::WA_DontShowOnScreen);
#endif
        // Without a size it never appears; the browser then gives it the page's.
        tab->window.resize(800, 600);
        auto* layout = new QVBoxLayout(&tab->window);
        layout->setContentsMargins(0, 0, 0, 0);
        tab->view = new Ladybird::WebContentView(&tab->window, {}, initial_state());
        layout->addWidget(tab->view);
        tab->view->show_in_page_host_of_its_own();
#if defined(AK_OS_LINUX)
        // The browser says the scale of the monitor its window is on, at first and whenever that changes.
        auto* screen = new Ladybird::WindowScreenObserver(tab->window);
        screen->on_device_pixel_ratio_change = [screen, view = tab->view] { view->set_device_pixel_ratio(screen->device_pixel_ratio()); };
#endif
        // Creates the native window now, while the app id above is its own.
        tab->window.winId();

        auto& view = *tab->view;
        view.on_state_change = [this, id, raw](auto const&) { report(id, *raw); };
        view.on_title_change = [this, id, raw](auto const&) { report(id, *raw); };
        view.on_url_change = [this, id, raw](auto const&) { report(id, *raw); };
        view.on_loading_state_change = [this, id, raw](bool) { report(id, *raw); };
        view.on_link_hover = [id](URL::URL const& url) { send("Link", QJsonArray { static_cast<qint64>(id), text(url.serialize()) }); };
        view.on_link_unhover = [id] { send("Link", QJsonArray { static_cast<qint64>(id), QString {} }); };
        view.on_close = [id] { send("Closed", static_cast<qint64>(id)); };
        view.on_open_new_view = [this](auto activate, auto, u64 view_id) { adopt(view_id, activate == Web::HTML::ActivateTab::No); };
        ask_the_browser(id, *raw);
        view.on_favicon_change = [id](Optional<Gfx::Bitmap const&> icon) {
            if (!icon.has_value())
                return;
            if (auto png = Gfx::PNGWriter::encode(*icon); !png.is_error()) {
                auto bytes = QByteArray(reinterpret_cast<char const*>(png.value().data()), static_cast<qsizetype>(png.value().size()));
                send("Icon", QJsonArray { static_cast<qint64>(id), QString::fromLatin1(bytes.toHex()) });
            }
        };
        m_tabs[id] = std::move(tab);
#ifdef AK_OS_MACOS
        auto* pointer = new PointerWatch(view, id);
        view.installEventFilter(pointer);
#endif
    }

    // The browser shows the page's dialogs and file pickers itself.
    void ask_the_browser(u64 id, Tab& tab)
    {
        auto view_id = static_cast<qint64>(id);
        auto dialog = [view_id, raw = &tab](QJsonValue const& kind, Utf16String const& message) {
            auto utf8 = message.to_utf8();
            send("Dialog", QJsonObject { { "view", view_id }, { "id", static_cast<qint64>(++raw->asked) }, { "kind", kind }, { "message", text(utf8) } });
        };
        auto& view = *tab.view;
        view.on_request_alert = [dialog, raw = &tab](auto const&, auto const& message, auto reply) {
            raw->answer = [reply = AK::move(reply)](Optional<QString>) mutable { reply(); };
            dialog("Alert", message);
        };
        view.on_request_confirm = [dialog, raw = &tab](auto const&, auto const& message, auto reply) {
            raw->answer = [reply = AK::move(reply)](Optional<QString> answer) mutable { reply(answer.has_value()); };
            dialog("Confirm", message);
        };
        view.on_request_prompt = [dialog, raw = &tab](auto const&, auto const& message, auto const& initial, auto reply) {
            raw->answer = [reply = AK::move(reply)](Optional<QString> answer) mutable {
                if (!answer.has_value())
                    return reply({});
                auto utf8 = answer->toUtf8();
                reply(Utf16String::from_utf8(StringView { utf8.constData(), static_cast<size_t>(utf8.size()) }));
            };
            auto utf8 = initial.to_utf8();
            dialog(QJsonObject { { "Prompt", text(utf8) } }, message);
        };
        view.on_withdraw_dialog = [view_id, raw = &tab] {
            raw->answer = nullptr;
            send("Gone", QJsonObject { { "view", view_id }, { "id", static_cast<qint64>(raw->asked) } });
        };
        view.on_request_file_picker = [view_id, raw = &tab](auto const& accepted, auto many, auto reply) {
            QJsonArray extensions;
            for (auto const& filter : accepted.filters) {
                if (auto const* extension = filter.template get_pointer<Web::HTML::FileFilter::Extension>()) 
                    {
                    auto utf8 = extension->value.to_utf8();
                    extensions << text(utf8);
                }
            }
            raw->files = [reply = AK::move(reply)](QStringList const& paths) mutable {
                Vector<Web::HTML::SelectedFile> selected;
                for (auto const& path : paths) {
                    auto utf8 = path.toUtf8();
                    if (auto file = WebView::create_selected_file(ByteString { utf8.constData(), static_cast<size_t>(utf8.size()) }); !file.is_error())
                        selected.append(file.release_value());
                }
                reply(selected);
            };
            send("Files", QJsonObject { { "view", view_id }, { "id", static_cast<qint64>(++raw->asked) }, { "many", many == Web::HTML::AllowMultipleFiles::Yes }, { "folder", false }, { "extensions", extensions } });
        };
        view.on_withdraw_file_picker = [view_id, raw = &tab] {
            raw->files = nullptr;
            send("Gone", QJsonObject { { "view", view_id }, { "id", static_cast<qint64>(raw->asked) } });
        };
    }

    void report(u64 id, Tab& tab)
    {
        auto& view = *tab.view;
        auto view_id = static_cast<qint64>(id);
        if (auto url = text(view.displayed_url().serialize()); url != tab.url && !url.isEmpty()) {
            tab.url = url;
            send("Url", QJsonArray { view_id, url });
        }
        auto title_utf8 = view.title().to_utf8();
        if (auto title = text(title_utf8); title != tab.title) {
            tab.title = title;
            send("Title", QJsonArray { view_id, title });
        }
        if (auto loading = view.is_loading(); loading != tab.loading) {
            tab.loading = loading;
            send("Progress", QJsonArray { view_id, loading ? QJsonValue(0.5) : QJsonValue(QJsonValue::Null) });
        }
        if (auto blocked = static_cast<qsizetype>(view.content_blocking_snapshot().blocked_resources.size()); blocked != tab.blocked) {
            tab.blocked = blocked;
            send("Blocked", QJsonArray { view_id, static_cast<qint64>(blocked) });
        }
        if (view.can_navigate_back() != tab.back || view.can_navigate_forward() != tab.forward) {
            tab.back = view.can_navigate_back();
            tab.forward = view.can_navigate_forward();
            send("History", QJsonObject { { "view", view_id }, { "back", tab.back }, { "forward", tab.forward } });
        }
    }

#ifdef AK_OS_MACOS
    // Tells the browser which pointer the page wants.
    struct PointerWatch : public QObject {
        PointerWatch(QObject& view, u64 id)
            : QObject(&view)
            , m_id(id)
        {
        }
        virtual bool eventFilter(QObject* view, QEvent* event) override
        {
            if (event->type() == QEvent::CursorChange) {
                auto name = Ladybird::BrowserHelperMac::pointer_name(static_cast<QWidget*>(view)->cursor());
                if (name != m_name) {
                    m_name = name;
                    send("Cursor", QJsonArray { static_cast<qint64>(m_id), name });
                }
            }
            return false;
        }
        u64 m_id;
        QString m_name;
    };
#endif

    void new_tab(QString const& url, bool behind)
    {
        if (m_tabs.empty())
            return;
        send("NewTab", QJsonObject { { "view", static_cast<qint64>(m_tabs.rbegin()->first) }, { "url", url }, { "behind", behind } });
    }

    // A page opened a window, which the engine has already made. The browser can only be given its
    // address, so it is watched until it has one, and then let go.
    void adopt(u64 view_id, bool behind)
    {
        auto* pending = new Ladybird::WebContentView(nullptr, view_id, initial_state());
        auto done = std::make_shared<bool>(false);
        auto look = [this, pending, behind, done] {
            auto url = text(pending->url().serialize());
            if (*done || url.isEmpty() || url == "about:blank")
                return;
            *done = true;
            new_tab(url, behind);
            pending->request_close();
            pending->deleteLater();
        };
        pending->on_state_change = [look](auto const&) { look(); };
        pending->on_url_change = [look](auto const&) { look(); };
        look();
    }

    Ladybird::Application& m_app;
    WebView::IsPrivate m_private;
    std::map<u64, std::unique_ptr<Tab>> m_tabs;
};

}

static ErrorOr<int> run(Main::Arguments arguments)
{
    if (arguments.strings.size() < 3)
        return Error::from_string_literal("usage: browser-ladybird DATA_DIR|--private LISTS_DIR TEMP_DIR UPLOADS_DIR");
    s_browser = fcntl(STDOUT_FILENO, F_DUPFD_CLOEXEC, 3);
    if (s_browser < 0 || dup2(STDERR_FILENO, STDOUT_FILENO) != STDOUT_FILENO)
        return Error::from_errno(errno);

    auto is_private = arguments.strings[1] == "--private"sv;

    // Ladybird is started as if with these; QApplication keeps them for good.
    static Vector<ByteString> storage;
    static Vector<char*> pointers;
    static Vector<StringView> strings;
    storage.append(arguments.strings[0]);
    if (is_private) {
        storage.append("--temporary-profile");
    } else {
        storage.append("--profile-path");
        storage.append(ByteString::formatted("{}/profile", arguments.strings[1]));
    }
    // The browser's own filter lists.
    if (auto rules = ByteString::formatted("{}/combined.txt", arguments.strings[2]); FileSystem::is_regular_file(rules)) {
        storage.append("--content-blocker-list");
        storage.append(move(rules));
    }
    for (auto& argument : storage) {
        pointers.append(const_cast<char*>(argument.characters()));
        strings.append(argument.view());
    }
    pointers.append(nullptr);

    MUST(Core::System::signal(SIGPIPE, SIG_IGN));
#ifdef AK_OS_MACOS
    Ladybird::BrowserHelperMac::before_application_starts();
#endif
    QCoreApplication::setAttribute(Qt::AA_DontCreateNativeWidgetSiblings);
    auto app = TRY(Ladybird::Application::create({ static_cast<int>(storage.size()), pointers.data(), strings.span() }));
    if (auto status = app->exit_status_if_done(); status.has_value())
        return *status;
    Ladybird::ChromeStyle::install_application_style();
    QApplication::setQuitOnLastWindowClosed(false);

#ifdef AK_OS_MACOS
    Ladybird::BrowserHelperMac::application_started();
#endif

    // The browser lists the downloads: no save dialog or notice of Ladybird's own.
    app->headless_downloads = true;
    // Saving fails without the folder.
    (void)Core::Directory::create(Core::StandardPaths::downloads_directory(), Core::Directory::CreateDirectories::Yes);
    Downloads downloads;
    Helper helper { *app, is_private ? WebView::IsPrivate::Yes : WebView::IsPrivate::No };
#ifdef AK_OS_MACOS
    Ladybird::PageHost::on_remote_layer = [&](QWidget& widget, u32 context_id) { helper.layer(widget, context_id); };
#endif

    QByteArray input;
    QSocketNotifier notifier(STDIN_FILENO, QSocketNotifier::Read);
    QObject::connect(&notifier, &QSocketNotifier::activated, [&] {
        char buffer[65536];
        auto n = ::read(STDIN_FILENO, buffer, sizeof(buffer));
        // The browser is gone.
        if (n <= 0) {
            notifier.setEnabled(false);
            QCoreApplication::exit(0);
            return;
        }
        input.append(buffer, n);
        for (auto end = input.indexOf('\n'); end >= 0; end = input.indexOf('\n')) {
            auto line = input.left(end);
            input.remove(0, end + 1);
            helper.receive(line);
        }
    });

    if (auto* hub = Ladybird::HubConnection::the_if_connected())
        hub->async_ui_did_start();

    return app->execute();
}

ErrorOr<int> ladybird_main(Main::Arguments arguments)
{
    auto status = TRY(run(arguments));
    // All is closed and stored, but threads of the pool may still have something to tell the event loop, which is gone:
    // no time for the cleaning up of libraries that exit() does.
    fflush(nullptr);
    _exit(status);
}
