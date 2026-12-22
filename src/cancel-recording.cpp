#include <obs-frontend-api.h>
#include <obs-module.h>
#include <pthread.h>
#include <util/bmem.h>
#include <util/platform.h>
#include <util/threading.h>

#include <QBoxLayout>
#include <QCoreApplication>
#include <QFile>
#include <QFileInfo>
#include <QLayout>
#include <QLayoutItem>
#include <QMainWindow>
#include <QPointer>
#include <QPushButton>
#include <QTimer>
#include <QWidget>
#include <atomic>
#include <string>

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
std::atomic<bool> g_deleting{false};
char* g_prevLastPath = nullptr;
pthread_mutex_t g_pathMutex = PTHREAD_MUTEX_INITIALIZER;

void set_prev_last_path(const char* path) {
  pthread_mutex_lock(&g_pathMutex);
  bfree(g_prevLastPath);
  g_prevLastPath = path ? bstrdup(path) : nullptr;
  pthread_mutex_unlock(&g_pathMutex);
}

char* take_prev_last_path() {
  pthread_mutex_lock(&g_pathMutex);
  char* path = g_prevLastPath;
  g_prevLastPath = nullptr;
  pthread_mutex_unlock(&g_pathMutex);
  return path;
}

void clear_pending() {
  g_discardPending.store(false);
  g_deleting.store(false);
  set_prev_last_path(nullptr);
}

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

static void finish_discard() {
  g_discardPending.store(false);
  g_deleting.store(false);
}

static bool is_deletable_file(const char* path) {
  if (!path || !*path) return false;
  QFileInfo fi(QString::fromUtf8(path));
  return fi.exists() && fi.isFile();
}

static void remove_file_with_retry(char* path, char* prevLast,
                                   int attemptsLeft) {
  char* target = path;

  if (!is_deletable_file(target)) {
    char* last = obs_frontend_get_last_recording();
    const bool changed = !prevLast || !last || strcmp(prevLast, last) != 0;
    if (is_deletable_file(last) && changed) {
      bfree(target);
      target = last;
    } else {
      bfree(last);
    }
  }

  if (is_deletable_file(target)) {
    const QString qpath = QString::fromUtf8(target);
    if (QFile::remove(qpath)) {
      clog(LOG_INFO, "discarded recording: %s", target);
      bfree(target);
      bfree(prevLast);
      finish_discard();
      return;
    }
    clog(LOG_WARNING, "remove failed, will retry: %s", target);
  } else {
    clog(LOG_INFO, "file not ready yet, retrying");
  }

  if (attemptsLeft > 0) {
    QObject* ctx = QCoreApplication::instance();
    auto retry = [target, prevLast, attemptsLeft]() {
      remove_file_with_retry(target, prevLast, attemptsLeft - 1);
    };
    if (ctx)
      QTimer::singleShot(250, ctx, retry);
    else {
      os_sleep_ms(250);
      retry();
    }
    return;
  }

  clog(LOG_WARNING,
       "failed to delete recording (no "
       "finalized file found)");
  bfree(target);
  bfree(prevLast);
  finish_discard();
}

void discard_last_recording() {
  if (g_deleting.exchange(true)) return;

  char* prevLast = take_prev_last_path();
  char* last = obs_frontend_get_last_recording();
  char* target = nullptr;
  if (is_deletable_file(last)) {
    target = last;
    last = nullptr;
  } else {
    bfree(last);
  }

  clog(LOG_INFO, "discarding cancelled recording");
  remove_file_with_retry(target, prevLast, 40);
}

void on_cancel_clicked() {
  if (!obs_frontend_recording_active()) return;
  if (g_discardPending.exchange(true)) return;

  char* last = obs_frontend_get_last_recording();
  set_prev_last_path(last);
  bfree(last);

  clog(LOG_INFO, "cancel requested, stopping recording");
  if (g_cancelButton) g_cancelButton->setEnabled(false);
  obs_frontend_recording_stop();
}

void frontend_event(enum obs_frontend_event event, void*) {
  switch (event) {
    case OBS_FRONTEND_EVENT_RECORDING_STARTED:
    case OBS_FRONTEND_EVENT_RECORDING_PAUSED:
    case OBS_FRONTEND_EVENT_RECORDING_UNPAUSED:
      post_to_ui([] { update_button_state(); });
      break;
    case OBS_FRONTEND_EVENT_RECORDING_STOPPED:
      post_to_ui([] {
        const bool pending = g_discardPending.load();
        clog(LOG_INFO, "recording stopped (discard_pending=%s)",
             pending ? "true" : "false");
        if (pending) {
          discard_last_recording();
        } else {
          clear_pending();
        }
        update_button_state();
      });
      break;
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
