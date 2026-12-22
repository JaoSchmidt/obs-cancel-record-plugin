#include <obs-frontend-api.h>
#include <obs-module.h>
#include <util/bmem.h>

#include <QBoxLayout>
#include <QCoreApplication>
#include <QLayout>
#include <QLayoutItem>
#include <QMainWindow>
#include <QPointer>
#include <QPushButton>
#include <QTimer>
#include <QWidget>
#include <atomic>
#include <cstdio>
#include <cstdlib>
#include <cstring>
#include <dirent.h>
#include <signal.h>
#include <string>
#include <unistd.h>

OBS_DECLARE_MODULE()

const char* obs_module_name(void) { return "cancel-recording"; }

const char* obs_module_description(void) {
  return "Adds an X button after Pause to cancel/discard the current "
         "recording.";
}

namespace {

template <typename... Args>
static void clog(int level, const char* format, Args... args) {
  const std::string prefixed = std::string("[cancel-recording] ") + format;
  blog(level, prefixed.c_str(), args...);
}

QPointer<QPushButton> g_cancelButton;
std::atomic<bool> g_discardPending{false};

void clear_pending() { g_discardPending.store(false); }

void post_to_ui(void (*fn)()) {
  QObject* ctx = g_cancelButton
                     ? static_cast<QObject*>(g_cancelButton.data())
                     : static_cast<QObject*>(QCoreApplication::instance());
  if (ctx)
    QTimer::singleShot(0, ctx, fn);
  else
    fn();
}

void update_button_state() {
  if (!g_cancelButton) return;
  const bool active = obs_frontend_recording_active();
  g_cancelButton->setVisible(active);
  g_cancelButton->setEnabled(active && !g_discardPending.load());
}

static bool kill_muxer_child(const char* path) {
  DIR* dir = opendir("/proc");
  if (!dir) return false;
  const pid_t self = getpid();
  bool killed = false;
  while (dirent* entry = readdir(dir)) {
    const pid_t pid = atoi(entry->d_name);
    if (pid <= 0 || pid == self) continue;

    char pathBuf[96];
    snprintf(pathBuf, sizeof(pathBuf), "/proc/%d/status", pid);
    FILE* status = fopen(pathBuf, "r");
    if (!status) continue;
    pid_t ppid = -1;
    char line[256];
    while (fgets(line, sizeof(line), status)) {
      if (strncmp(line, "PPid:", 5) == 0) {
        ppid = atoi(line + 5);
        break;
      }
    }
    fclose(status);
    if (ppid != self) continue;

    snprintf(pathBuf, sizeof(pathBuf), "/proc/%d/cmdline", pid);
    FILE* cmdline = fopen(pathBuf, "rb");
    if (!cmdline) continue;
    char args[4096];
    const size_t n = fread(args, 1, sizeof(args) - 1, cmdline);
    args[n] = '\0';
    fclose(cmdline);

    bool isMuxer = false;
    bool matchesPath = false;
    for (size_t i = 0; i < n;) {
      const char* arg = args + i;
      if (!isMuxer && strstr(arg, "obs-ffmpeg-mux")) isMuxer = true;
      if (strcmp(arg, path) == 0) matchesPath = true;
      i += strlen(arg) + 1;
    }
    if (isMuxer && matchesPath) {
      if (kill(pid, SIGKILL) == 0) {
        clog(LOG_INFO, "killed ffmpeg-mux child %d for %s", pid, path);
        killed = true;
      } else {
        clog(LOG_WARNING, "failed to kill ffmpeg-mux child %d", pid);
      }
    }
  }
  closedir(dir);
  return killed;
}

void on_cancel_clicked() {
  if (!obs_frontend_recording_active()) return;
  if (g_discardPending.exchange(true)) return;

  clog(LOG_INFO, "cancel requested, stopping recording");
  if (g_cancelButton) g_cancelButton->setEnabled(false);

  obs_output_t* out = obs_frontend_get_recording_output();
  obs_data_t* settings = out ? obs_output_get_settings(out) : nullptr;
  const char* path = settings ? obs_data_get_string(settings, "path") : nullptr;
  char* last = obs_frontend_get_last_recording();
  const char* target = (path && *path) ? path : last;
  if (target) {
    if (!kill_muxer_child(target))
      clog(LOG_WARNING, "ffmpeg-mux child not found for %s", target);
  } else {
    clog(LOG_WARNING, "no recording file found to delete");
  }
  bfree(last);
  obs_data_release(settings);
  obs_output_release(out);

  obs_frontend_recording_stop();

  obs_output_t* activeOut = obs_frontend_get_recording_output();
  if (obs_output_active(activeOut)) {
    obs_output_force_stop(activeOut);
    obs_output_end_data_capture(activeOut);
    clog(LOG_INFO, "force-ended data capture for canceled recording");
  }
  obs_output_release(activeOut);
}

void frontend_event(enum obs_frontend_event event, void*) {
  switch (event) {
    case OBS_FRONTEND_EVENT_RECORDING_STARTED:
    case OBS_FRONTEND_EVENT_RECORDING_PAUSED:
    case OBS_FRONTEND_EVENT_RECORDING_UNPAUSED:
      post_to_ui([] { update_button_state(); });
      break;
    case OBS_FRONTEND_EVENT_RECORDING_STOPPED:
    case OBS_FRONTEND_EVENT_EXIT:
    case OBS_FRONTEND_EVENT_SCRIPTING_SHUTDOWN:
      post_to_ui([] {
        clear_pending();
        update_button_state();
      });
      break;
    default:
      break;
  }
}

static QBoxLayout* find_layout_containing_layout(QLayout* layout,
                                                 QWidget* target);

static QBoxLayout* find_layout_containing(QWidget* root, QWidget* target) {
  if (!root) return nullptr;
  if (auto* layout = root->layout()) {
    for (int i = 0; i < layout->count(); ++i) {
      QLayoutItem* item = layout->itemAt(i);
      if (!item) continue;
      if (item->widget() == target) return qobject_cast<QBoxLayout*>(layout);
      if (item->layout()) {
        if (auto* found = find_layout_containing_layout(item->layout(), target))
          return found;
      }
    }
  }
  for (QObject* child : root->children()) {
    if (auto* w = qobject_cast<QWidget*>(child)) {
      if (auto* found = find_layout_containing(w, target)) return found;
    }
  }
  return nullptr;
}

static QBoxLayout* find_layout_containing_layout(QLayout* layout,
                                                 QWidget* target) {
  if (!layout) return nullptr;
  for (int i = 0; i < layout->count(); ++i) {
    QLayoutItem* item = layout->itemAt(i);
    if (!item) continue;
    if (item->widget() == target) return qobject_cast<QBoxLayout*>(layout);
    if (item->layout()) {
      if (auto* found = find_layout_containing_layout(item->layout(), target))
        return found;
    }
  }
  return nullptr;
}

static QBoxLayout* find_button_layout(QWidget* from, QPushButton* button) {
  for (QWidget* w = from; w; w = w->parentWidget()) {
    if (auto* box = qobject_cast<QBoxLayout*>(w->layout())) {
      if (box->indexOf(button) >= 0) return box;
    }
    if (auto* found = find_layout_containing(w, button)) return found;
  }
  return find_layout_containing(from ? from->window() : nullptr, button);
}

void create_button(void*) {
  auto* main = static_cast<QMainWindow*>(obs_frontend_get_main_window());
  if (!main) return;

  auto* pauseButton = main->findChild<QPushButton*>("pauseRecordButton");
  if (!pauseButton) {
    clog(LOG_WARNING, "pauseRecordButton not found");
    return;
  }

  auto* layout = find_button_layout(pauseButton, pauseButton);
  if (!layout) {
    clog(LOG_WARNING,
         "controls layout not found (pause parent=%s "
         "layout=%s)",
         pauseButton->parentWidget()
             ? pauseButton->parentWidget()->metaObject()->className()
             : "null",
         (pauseButton->parentWidget() && pauseButton->parentWidget()->layout())
             ? pauseButton->parentWidget()->layout()->metaObject()->className()
             : "null");
    return;
  }

  if (main->findChild<QPushButton*>("cancelRecordButton")) return;

  auto* btn = new QPushButton(pauseButton->parentWidget());
  btn->setText(QStringLiteral("x"));
  btn->setObjectName(QStringLiteral("cancelRecordButton"));
  btn->setToolTip(QStringLiteral("Cancel recording (discard)"));
  btn->setVisible(false);
  btn->setEnabled(false);

  const int h = pauseButton->sizeHint().height();
  const int w = pauseButton->sizeHint().width();
  const int dim = h > 0 ? h : 34;
  btn->setFixedSize(w > 0 ? w : dim, dim);
  btn->setSizePolicy(QSizePolicy::Preferred,
                     pauseButton->sizePolicy().verticalPolicy());
  btn->setStyleSheet(
      QStringLiteral("QPushButton#cancelRecordButton { padding: 0px; margin: "
                     "0px; font-weight: bold; text-align: center; }"));

  int index = layout->indexOf(pauseButton);
  if (index >= 0) {
    layout->insertWidget(index + 1, btn);
    layout->setAlignment(btn, Qt::AlignTop);
  } else {
    layout->addWidget(btn);
  }

  QObject::connect(btn, &QPushButton::clicked, [] { on_cancel_clicked(); });

  g_cancelButton = btn;
  update_button_state();
  clog(LOG_INFO, "cancel button inserted after pauseRecordButton");
}

void destroy_button(void*) {
  if (g_cancelButton) {
    g_cancelButton->disconnect();
    g_cancelButton->deleteLater();
    g_cancelButton = nullptr;
  }
}

}  // namespace

bool obs_module_load(void) {
  obs_frontend_add_event_callback(frontend_event, nullptr);
  obs_queue_task(OBS_TASK_UI, create_button, nullptr, false);
  clog(LOG_INFO, "loaded");
  return true;
}

void obs_module_unload(void) {
  obs_frontend_remove_event_callback(frontend_event, nullptr);
  obs_queue_task(OBS_TASK_UI, destroy_button, nullptr, false);
  clear_pending();
  clog(LOG_INFO, "unloaded");
}
