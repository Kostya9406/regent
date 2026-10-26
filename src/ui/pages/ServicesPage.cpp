#include "ui/Safe.h"
#include "ui/pages/Pages.h"
#include "ui/Theme.h"

#include <QCoreApplication>
#include "core/Actions.h"
#include "core/Services.h"
#include "core/OperationController.h"
#include "core/JournalController.h"

#include <QComboBox>
#include <QDateTime>
#include <QJsonDocument>
#include <QJsonObject>
#include <QPlainTextEdit>
#include <QPointer>
#include <QProcess>
#include <QTimer>
#include <QToolButton>
#include <QHBoxLayout>
#include <QHeaderView>
#include <QInputDialog>
#include <QLabel>
#include <QLineEdit>
#include <QMenu>
#include <QMessageBox>
#include <QPushButton>
#include <QScrollBar>
#include <QTreeWidget>
#include <QVBoxLayout>
#include "ui/Async.h"

#include <QDBusObjectPath>
#include <QDBusPendingCallWatcher>
#include <QDBusPendingReply>

namespace td::ui {

namespace {

class ServicesPage : public Page {
public:
  explicit ServicesPage(QWidget *parent) : Page(parent) {
    tree_ = new QTreeWidget;
    tree_->setRootIsDecorated(false);
    tree_->setAlternatingRowColors(true);
    tree_->setHeaderLabels({tr("Running"), tr("Name"), tr("PID"), tr("Description"), tr("State"), tr("Startup")});
    tree_->header()->resizeSection(0, 80);
    tree_->header()->resizeSection(1, 330);
    tree_->header()->resizeSection(2, 80);
    tree_->header()->resizeSection(3, 360);
    tree_->header()->resizeSection(4, 140);
    tree_->setSortingEnabled(true);
    tree_->sortByColumn(1, Qt::AscendingOrder);
    tree_->setContextMenuPolicy(Qt::CustomContextMenu);
    connect(tree_, &QTreeWidget::customContextMenuRequested, this, [this](const QPoint &pos) {
      QTreeWidgetItem *at = tree_->itemAt(pos);
      if (!at) return;
      tree_->setCurrentItem(at);
      QMenu m(this);
      m.addAction(tr("&Start"), this, [this] { Control("StartUnit"); });
      m.addAction(tr("S&top"), this, [this] { Control("StopUnit"); });
      m.addAction(tr("&Restart"), this, [this] { Control("RestartUnit"); });
      m.exec(tree_->viewport()->mapToGlobal(pos));
    });
    note_ = new QLabel;
    note_->setObjectName("Dim");
    note_->setWordWrap(true);
    // The selected unit's recent journal, errors in red: why did it fail?
    journal_ = new QPlainTextEdit;
    journal_->setObjectName("ServiceJournal");
    journal_->setReadOnly(true);
    journal_->setMaximumBlockCount(services::JournalController::kMaxRecords);
    journal_->setLineWrapMode(QPlainTextEdit::NoWrap);
    journal_->setFont(theme::Mono(12));
    journal_->setPlaceholderText(tr("Select a service to see its journal"));
    journal_->setAccessibleName(tr("Service journal"));
    // Refreshed when a job of the selected unit finishes, whichever page started it.
    journalController_ = new services::JournalController(this, services::OperationController::Instance());
    // A chatty unit changes the journal many times a second: draw it at most ten times.
    renderTimer_ = new QTimer(this);
    renderTimer_->setSingleShot(true);
    renderTimer_->setInterval(100);
    connect(renderTimer_, &QTimer::timeout, this, [this] { RenderJournal(); });
    connect(journalController_, &services::JournalController::Changed, this, [this] {
      if (!renderTimer_->isActive()) renderTimer_->start();
    });
    journalTimer_ = new QTimer(this);
    journalTimer_->setSingleShot(true);
    journalTimer_->setInterval(250);  // scrolling through the list must not spawn a journalctl per row
    connect(journalTimer_, &QTimer::timeout, this, [this] { LoadJournal(); });
    // The journal pane opens with the first selected service: empty, it only took room.
    journal_->hide();
    connect(tree_, &QTreeWidget::currentItemChanged, this, [this](QTreeWidgetItem *cur) {
      // A list rebuild passes through "nothing selected" and back to the same
      // unit: that keeps the pane, its focus and its reader as they are.
      if (!cur) return;
      if (startStop_) startStop_->setText(cur->data(0, Qt::UserRole).toBool() ? tr("Sto&p") : tr("&Start"));
      if (listBus_ != journalController_->SelectedBus() || cur->text(1) != journalController_->Unit())
        journalTimer_->start();
      SyncJournal();
    });
    auto *l = new QVBoxLayout(this);
    l->setContentsMargins(0, 0, 0, 8);
    l->addWidget(tree_, 3);
    journalStatus_ = new QLabel;
    journalStatus_->setObjectName("Dim");
    journalStatus_->setAccessibleName(tr("Journal status"));
    journalStatus_->setTextFormat(Qt::PlainText);  // carries journalctl's own error text
    journalStatus_->setWordWrap(true);
    journalStatus_->hide();
    l->addWidget(journalStatus_);
    l->addWidget(journal_, 2);
    l->addWidget(note_);
  }

  QString Id() const override { return "services"; }
  QString Title() const override { return tr("Services"); }
  void FocusFilter() override { filter_->setFocus(); }

  void BuildHeader(QHBoxLayout *h) override {
    bus_ = new QComboBox;
    bus_->addItems({tr("System"), tr("User")});
    bus_->setToolTip(tr("System services, or your user's services (systemctl --user)"));
    bus_->setSizeAdjustPolicy(QComboBox::AdjustToContents);
    connect(bus_, &QComboBox::currentIndexChanged, this, [this] {
      if (startStop_) startStop_->setEnabled(false);
      Reload();
    });
    h->addWidget(bus_);
    filter_ = new QLineEdit;
    filter_->setPlaceholderText(tr("Filter services"));
    filter_->setClearButtonEnabled(true);
    filter_->setMinimumWidth(110);
    connect(filter_, &QLineEdit::textChanged, this, [this] { Show(); });
    h->addWidget(filter_, 1);
    // Says what it will do to the selected service: Start, or Stop.
    startStop_ = new QPushButton(tr("&Start"));
    startStop_->setToolTip(tr("Start or stop the selected service"));
    startStop_->setEnabled(false);
    connect(startStop_, &QPushButton::clicked, this, [this] {
      QTreeWidgetItem *it = tree_->currentItem();
      if (it) Control(it->data(0, Qt::UserRole).toBool() ? "StopUnit" : "StartUnit");
    });
    h->addWidget(startStop_);
    auto *log = journalToggle_ = new QToolButton;
    log->setText(tr("&Journal"));
    log->setCheckable(true);
    log->setChecked(true);
    log->setToolTip(tr("Show the selected service's journal (Ctrl+J)"));
    log->setShortcut(QKeySequence(Qt::CTRL | Qt::Key_J));
    connect(log, &QToolButton::toggled, this, [this](bool on) {
      journalWanted_ = on;
      if (on) LoadJournal();  // the selection may have moved while the pane was off
      SyncJournal();
    });
    h->addWidget(log);
    follow_ = new QToolButton;
    follow_->setText(tr("Follow"));
    follow_->setCheckable(true);
    follow_->setChecked(true);
    follow_->setToolTip(tr("Keep reading new records as they are written"));
    connect(follow_, &QToolButton::toggled, journalController_, &services::JournalController::SetFollow);
    h->addWidget(follow_);
    pause_ = new QToolButton;
    pause_->setText(tr("Pause"));
    pause_->setCheckable(true);
    pause_->setToolTip(tr("Stop reading; resuming loads the current tail"));
    connect(pause_, &QToolButton::toggled, journalController_, &services::JournalController::SetPaused);
    h->addWidget(pause_);
    journalSearch_ = new QLineEdit;
    journalSearch_->setPlaceholderText(tr("Search journal"));
    journalSearch_->setClearButtonEnabled(true);
    connect(journalSearch_, &QLineEdit::textChanged, this, [this] { RenderJournal(); });
    h->addWidget(journalSearch_);
    severity_ = new QComboBox;
    severity_->addItems({tr("All levels"), tr("Warning+"), tr("Error+"), tr("Critical+")});
    connect(severity_, &QComboBox::currentIndexChanged, this, [this] { RenderJournal(); });
    h->addWidget(severity_);
    auto *refreshJournal = new QToolButton;
    refreshJournal->setText(tr("Refresh journal"));
    connect(refreshJournal, &QToolButton::clicked, journalController_, &services::JournalController::Refresh);
    h->addWidget(refreshJournal);
  }

  bool SelectService(bool user, const QString &unit) override {
    wanted_ = unit;
    wantedBus_ = user ? services::Bus::User : services::Bus::System;
    if (journalToggle_ && !journalToggle_->isChecked()) journalToggle_->setChecked(true);
    journalWanted_ = true;
    // The journal follows at once, even before the list of that bus arrives.
    journalTimer_->stop();
    journalController_->Select(wantedBus_, unit);
    if (bus_ && bus_->currentIndex() != (user ? 1 : 0)) bus_->setCurrentIndex(user ? 1 : 0);  // reloads
    else if (loaded_ && listBus_ == wantedBus_) Show();
    SyncJournal();
    return true;
  }

  void Update(const SnapshotPtr &s) override {
    // The unit list is re-read every few seconds, not every sample.
    if (busy_ || (loaded_ && s->generation - loadedAt_ < 5)) return;
    loadedAt_ = s->generation;
    Reload();
  }

protected:
  void hideEvent(QHideEvent *event) override {
    journalController_->SetVisible(false);
    Page::hideEvent(event);
  }
  void showEvent(QShowEvent *event) override {
    Page::showEvent(event);
    SyncJournal();
  }

private:
  // Only shows or hides the pane; the reader runs while it is visible.
  void SyncJournal() {
    // A bus switch can land on a list with no row for the unit the journal
    // is still following; drop the selection rather than keep showing the
    // other bus's unit under this bus's list. Not while the list on screen
    // is still the old bus's (a reload is in flight) or a select-after-reload
    // is pending: that selection was just made on purpose.
    if (loaded_ && listBus_ == Bus() && wanted_.isEmpty() &&
        listBus_ != journalController_->SelectedBus() && !tree_->currentItem() &&
        !journalController_->Unit().isEmpty())
      journalController_->Select(listBus_, {});
    const bool visible = journalWanted_ && isVisible() &&
                         (tree_->currentItem() || !journalController_->Unit().isEmpty());
    journal_->setVisible(visible);
    journalStatus_->setVisible(visible);
    journalController_->SetVisible(visible);
  }

  services::Bus Bus() const {
    return bus_ && bus_->currentIndex() == 1 ? services::Bus::User : services::Bus::System;
  }

  void Reload() {
    if (busy_) {
      reloadPending_ = true;  // e.g. the bus changed mid-load: load again when this one lands
      return;
    }
    busy_ = true;
    if (startStop_) startStop_->setEnabled(listBus_ == Bus() && loaded_);
    services::Bus bus = Bus();
    struct Loaded {
      QVector<services::Service> list;
      QString error;
      services::Bus bus;
    };
    RunAsync<Loaded, ServicesPage>(
        this,
        [bus] {
          Loaded l{{}, {}, bus};
          l.list = services::List(bus, &l.error);
          return l;
        },
        [](ServicesPage *p, const Loaded &l) {
          p->busy_ = false;
          p->loaded_ = true;
          p->list_ = l.list;
          p->listBus_ = l.bus;
          p->error_ = l.error;
          p->Show();
          if (p->reloadPending_ || l.bus != p->Bus()) {
            p->reloadPending_ = false;
            p->Reload();
          }
        });
  }

  void Show() {
    // Controls act on the bus the list came from, and only when that is the bus on screen.
    if (startStop_) startStop_->setEnabled(listBus_ == Bus());
    QString cur = tree_->currentItem() ? tree_->currentItem()->text(1) : QString();
    if (!wanted_.isEmpty() && listBus_ == wantedBus_) {  // Show journal, from a failed operation
      cur = wanted_;
      wanted_.clear();
      if (filter_ && !filter_->text().isEmpty()) {
        const QSignalBlocker block(filter_);
        filter_->clear();
      }
    }
    QString f = filter_ ? filter_->text().trimmed() : QString();
    const int scroll = tree_->verticalScrollBar()->value();  // a refresh must not move the list
    tree_->setUpdatesEnabled(false);
    tree_->setSortingEnabled(false);
    tree_->clear();
    int running = 0;
    for (const services::Service &s : list_) {
      bool on = s.active == "active";
      running += on;
      if (!f.isEmpty() && !s.name.contains(f, Qt::CaseInsensitive) && !s.description.contains(f, Qt::CaseInsensitive)) continue;
      auto *it = new QTreeWidgetItem(tree_, {on ? "●" : "○", s.name, s.mainPid ? QString::number(s.mainPid) : "—",
                                             s.description, s.active + " (" + s.sub + ")", s.fileState});
      it->setData(0, Qt::UserRole, on);
      it->setForeground(0, s.active == "failed" ? theme::Bad() : on ? theme::Good() : theme::Dim());
      if (s.active == "failed") it->setForeground(4, theme::Bad());
      if (s.name == cur) tree_->setCurrentItem(it);
    }
    tree_->setSortingEnabled(true);
    tree_->verticalScrollBar()->setValue(scroll);
    tree_->setUpdatesEnabled(true);
    QString busName = listBus_ == services::Bus::System ? tr("system") : tr("user");
    note_->setText(error_.isEmpty() ? tr("%1 %2 services · %3 running · read over D-Bus from systemd")
                                          .arg(list_.size()).arg(busName).arg(running)
                                    : tr("systemd did not answer: %1").arg(error_));
    SyncJournal();  // a bus switch may leave no row for the unit the journal was following
  }

  // Select() does nothing for the unit already shown, so a list refresh never restarts the reader.
  void LoadJournal() {
    QTreeWidgetItem *it = tree_->currentItem();
    if (!it) return;
    journalController_->Select(listBus_, it->text(1));
    SyncJournal();
  }

  void RenderJournal() {
    if (!journal_) return;
    QScrollBar *bar = journal_->verticalScrollBar();
    const bool bottom = bar->value() >= bar->maximum() - 2;
    const int oldScroll = bar->value();
    journal_->clear();
    const QString search = journalSearch_ ? journalSearch_->text() : QString();
    const int maxPriority = !severity_ || severity_->currentIndex() == 0 ? 7
                                : severity_->currentIndex() == 1 ? 4
                                : severity_->currentIndex() == 2 ? 3 : 2;
    for (const auto &record : journalController_->Records()) {
      if (!record.diagnostic && (record.priority > maxPriority ||
          !record.message.contains(search, Qt::CaseInsensitive))) continue;
      const QString when = record.timestampUsec
                               ? QDateTime::fromMSecsSinceEpoch(record.timestampUsec / 1000).toString("MM-dd HH:mm:ss")
                               : QStringLiteral("—");
      const QColor color = record.diagnostic || record.priority <= 3 ? theme::Bad()
                            : record.priority == 4 ? theme::Warn() : theme::Text();
      journal_->appendHtml(QString("<span style='color:%1'>%2</span> <span style='color:%3'>%4</span>")
                               .arg(theme::Dim().name(), when, color.name(), record.message.toHtmlEscaped()));
    }
    journalStatus_->setText(journalController_->Status());
    if (bottom) bar->setValue(bar->maximum());
    else bar->setValue(oldScroll);
  }

  void Control(const QString &action) {
    QTreeWidgetItem *it = tree_->currentItem();
    if (!it || listBus_ != Bus() || busy_) return;
    QString unit = it->text(1);
    services::Bus bus = listBus_;
    QString busName = bus == services::Bus::System ? tr("system") : tr("user");
    QString verb = action == "StartUnit" ? tr("Start") : action == "StopUnit" ? tr("Stop") : tr("Restart");
    if (action != "StartUnit" && actions::CriticalUnit(unit)) {
      safe::information(this, verb, tr("%1 keeps the desktop session running; Regent will not %2 it.")
                                               .arg(unit, verb.toLower()));
      return;
    }
    if (action != "StartUnit" &&
        safe::question(this, verb, tr("%1 the %2 service %3?").arg(verb, busName, unit)) != QMessageBox::Yes)
      return;
    emit Status(tr("%1 %2…").arg(verb, unit));
    QPointer<ServicesPage> self(this);
    // The window reports a failure and offers the journal; the journal
    // controller refreshes itself from the same notification.
    services::OperationController::Instance()->Start(bus, unit, action, [self, unit, verb](const services::OperationEvent &event) {
      if (!self) return;
      if (event.stage == services::OperationEvent::Stage::Sending)
        emit self->Status(self->tr("%1 %2: sending request…").arg(verb, unit));
      else if (event.stage == services::OperationEvent::Stage::Running)
        emit self->Status(self->tr("%1 %2: systemd job running…").arg(verb, unit));
      else {
        emit self->Status(event.success ? self->tr("%1 %2 completed").arg(verb, unit)
                                        : self->tr("%1 %2 failed: %3").arg(verb, unit, event.result));
        self->Reload();  // the new state, now
      }
    });
  }

  QTreeWidget *tree_;
  QLabel *note_;
  QPlainTextEdit *journal_;
  QLabel *journalStatus_;
  QTimer *journalTimer_;
  QTimer *renderTimer_;
  QToolButton *journalToggle_ = nullptr;
  QString wanted_;  // SelectService: select this unit once its bus's list is shown
  services::Bus wantedBus_ = services::Bus::System;
  services::JournalController *journalController_;
  QToolButton *follow_ = nullptr;
  QToolButton *pause_ = nullptr;
  QLineEdit *journalSearch_ = nullptr;
  QComboBox *severity_ = nullptr;
  QLineEdit *filter_ = nullptr;
  QComboBox *bus_ = nullptr;
  QVector<services::Service> list_;
  QString error_;
  QPushButton *startStop_ = nullptr;
  bool journalWanted_ = true;  // the Journal switch; the pane shows once a service is selected
  services::Bus listBus_ = services::Bus::System;
  bool busy_ = false, loaded_ = false, reloadPending_ = false;
  quint64 loadedAt_ = 0;
};

}  // namespace

Page *CreateServicesPage(QWidget *parent) { return new ServicesPage(parent); }

}  // namespace td::ui
