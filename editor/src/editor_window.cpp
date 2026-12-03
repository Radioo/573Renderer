#include "editor_window.h"

#include "editor_busy.h"
#include "editor_files.h"
#include "editor_jobs.h"
#include "editor_open.h"
#include "editor_filter.h"
#include "editor_graph.h"
#include "editor_commands.h"
#include "editor_host.h"
#include "editor_inspector.h"
#include "editor_script_editor.h"
#include "editor_script_ide.h"
#include "editor_notices.h"
#include "editor_popover.h"
#include "editor_selection_bar.h"
#include "editor_stage_bar.h"
#include "editor_theme.h"
#include "editor_start_screen.h"
#include "editor_tool_strip.h"

#include "editor_layout.h"
#include "editor_timeline.h"
#include "editor_timeline_bar.h"
#include "editor_viewport.h"

#include "document/animation_settings.h"
#include "document/authored.h"
#include "document/camera_edit.h"
#include "document/clip_edit.h"
#include "document/document.h"
#include "document/outline.h"
#include "document/history.h"
#include "document/inspector.h"
#include "document/library_call.h"
#include "document/placement_edit.h"
#include "document/project.h"

#include <DockAreaWidget.h>
#include <DockManager.h>
#include <DockWidget.h>

#include <QAction>
#include <QApplication>
#include <QCloseEvent>
#include <QComboBox>
#include <QDir>
#include <QElapsedTimer>
#include <QFileDialog>
#include <QDebug>
#include <QFileInfo>
#include <QUrl>
#include <QMimeData>
#include <QDropEvent>
#include <QDragEnterEvent>
#include <QHeaderView>
#include <QImage>
#include <QKeySequence>
#include <QLineEdit>
#include <QListWidget>
#include <QMenu>
#include <QMenuBar>
#include <QMessageBox>
#include <QScrollArea>
#include <QSettings>
#include <QSize>
#include <QStackedWidget>
#include <QStatusBar>
#include <QString>
#include <QTableWidget>
#include <QTableWidgetItem>
#include <QTimer>
#include <QTreeWidget>
#include <QPixmap>
#include <QIcon>
#include <QTabWidget>
#include <QTreeWidgetItem>
#include <QTreeWidgetItemIterator>
#include <QHBoxLayout>
#include <QVBoxLayout>
#include <QVariant>

#include <array>
#include <cstddef>
#include <cstdint>
#include <ios>
#include <iterator>
#include <string>
#include <string_view>
#include <tuple>
#include <utility>
#include <variant>
#include <vector>

namespace Editor {

namespace {

constexpr int kPathRole = Qt::UserRole;
constexpr int kNameRole = Qt::UserRole + 2;
constexpr int kThumbnailSide = 24;
constexpr int kEditsRole = Qt::UserRole + 1;
constexpr int kResizeDelayMs = 120;
constexpr int kStageShare = 592;
constexpr int kTimelineShare = 340;
constexpr int kPackageShare = 262;
constexpr int kLibraryShare = 330;
constexpr int kStageWidth = 1280;
constexpr int kInspectorWidth = 320;
constexpr int kLeftColumnWidth = 290;
constexpr int kLeastSideWidth = 220;
constexpr int kLeastInspectorWidth = 260;
constexpr int kLeastTimingHeight = 180;

ads::CDockWidget* MakePanel(const QString& title, QWidget* content) {
    auto* dock = new ads::CDockWidget(title);
    dock->setWidget(content);
    return dock;
}

QString RoleText(Document::Role role) {
    const std::string_view name = Document::RoleName(role);
    return QString::fromUtf8(name.data(), static_cast<int>(name.size()));
}

QString KindText(const Document::Node& node) {
    if (node.kind == Ifs::EntryKind::Directory) return QObject::tr("directory");
    if (node.kind == Ifs::EntryKind::Special) return QObject::tr("special");
    if (node.super_index)
        return QObject::tr("in super image %1").arg(static_cast<int>(*node.super_index));
    return RoleText(node.role);
}

void AddNodes(const std::vector<Document::Node>& nodes, QTreeWidget* tree,
              QTreeWidgetItem* parent) {
    for (const Document::Node& node : nodes) {
        auto* item = parent == nullptr ? new QTreeWidgetItem(tree) : new QTreeWidgetItem(parent);
        item->setText(0, QString::fromStdString(node.name));
        item->setText(1, KindText(node));
        if (node.kind != Ifs::EntryKind::Directory)
            item->setText(2, QString::number(node.stored_size));
        item->setData(0, kPathRole, QString::fromStdString(node.path));
        AddNodes(node.children, tree, item);
    }
}

void AddShape(const std::vector<Document::Node>& nodes, QStringList& shape) {
    for (const Document::Node& node : nodes) {
        shape.append(QString::fromStdString(node.path));
        AddShape(node.children, shape);
    }
}

QStringList PackageShape(const Document::File& file) {
    QStringList shape;
    AddShape(file.Nodes(), shape);
    return shape;
}

int CountNodes(const std::vector<Document::Node>& nodes) {
    int total = 0;
    for (const Document::Node& node : nodes)
        total += 1 + CountNodes(node.children);
    return total;
}

const Document::Node* FirstAnimation(const std::vector<Document::Node>& nodes) {
    for (const Document::Node& node : nodes) {
        if (node.role == Document::Role::Animation) return &node;
        if (const Document::Node* found = FirstAnimation(node.children); found != nullptr)
            return found;
    }
    return nullptr;
}

QTreeWidgetItem* ItemForPath(QTreeWidget* tree, const QString& path) {
    for (QTreeWidgetItemIterator it(tree); *it != nullptr; ++it) {
        if ((*it)->data(0, kPathRole).toString() == path) return *it;
    }
    return nullptr;
}

}

Window::Window() {
    BuildPanels();
    BuildMenus();
    stage_bar_->Build();
    tool_strip_->Build();
    timeline_bar_->Build();
    BuildTopBar();
    BuildStatusBar();
    RefreshState();
    setAcceptDrops(true);
    resize(1600, 900);
    RestoreLayout(*this, *docks_);
    const QString game_dir = QSettings().value(kGameDirKey).toString();
    if (game_dir.isEmpty()) {
        RefreshStatus();
        RefreshStartScreen();
        return;
    }
    StartHost(game_dir);
    RefreshStatus();
    RefreshStartScreen();
}

Window::~Window() {
    pool_.clear();
    pool_.waitForDone();
}

void Window::BuildPanels() {
    ads::CDockManager::setConfigFlag(ads::CDockManager::ActiveTabHasCloseButton, false);
    ads::CDockManager::setConfigFlag(ads::CDockManager::AllTabsHaveCloseButton, false);
    ads::CDockManager::setConfigFlag(ads::CDockManager::DockAreaHasCloseButton, false);
    ads::CDockManager::setConfigFlag(ads::CDockManager::DockAreaHasUndockButton, false);
    ads::CDockManager::setConfigFlag(ads::CDockManager::DockAreaHasTabsMenuButton, false);
    ads::CDockManager::setConfigFlag(ads::CDockManager::DockAreaHideDisabledButtons, true);
    ads::CDockManager::setConfigFlag(ads::CDockManager::HideSingleCentralWidgetTitleBar, true);
    ads::CDockManager::setConfigFlag(ads::CDockManager::FocusHighlighting, false);
    docks_ = new ads::CDockManager(this);
    docks_->setStyleSheet(Theme::DockStyle());
    commands_ = new Commands(this);

    viewport_ = new Viewport;
    package_tree_ = new QTreeWidget;
    package_tree_->setObjectName("package");
    package_tree_->setHeaderLabels({tr("Entry"), tr("Kind"), tr("Size")});
    connect(package_tree_, &QTreeWidget::itemSelectionChanged, this, &Window::ShowSelectedEntry);
    package_tree_->setContextMenuPolicy(Qt::CustomContextMenu);
    connect(package_tree_, &QTreeWidget::customContextMenuRequested, this,
            [this](const QPoint& at) { ShowPackageMenu(package_tree_->mapToGlobal(at)); });

    inspector_panel_ = new Inspector;
    inspector_ = inspector_panel_->Raw();
    connect(inspector_panel_, &Inspector::ValueEdited, this, &Window::ApplyViewEdit);
    connect(inspector_panel_, &Inspector::ScriptCompiled, this, &Window::CompileFrameScript);
    connect(inspector_panel_, &Inspector::ScriptOpenAsked, this, [this] { ShowScriptIde(true); });
    connect(inspector_panel_, &Inspector::ScriptNameChosen, this, &Window::GoToName);
    connect(inspector_panel_, &Inspector::KeyingToggled, this, &Window::ToggleViewKeying);
    connect(inspector_panel_, &Inspector::ColourPicked, this, &Window::PickViewColour);
    connect(inspector_panel_, &Inspector::EaseChosen, this, &Window::ApplySelectedKeysEase);
    connect(inspector_panel_, &Inspector::CharacterReplaceAsked, this,
            &Window::ReplaceCharacterOnDepth);
    connect(inspector_panel_, &Inspector::CharacterDropped, this, [this](uint16_t character) {
        if (depth_) UseCharacterOnDepth(character, static_cast<uint16_t>(*depth_));
    });
    connect(inspector_panel_, &Inspector::BlendChosen, this,
            [this](int value) { EditPlacementFieldOnDepth("Blend", QString::number(value)); });
    connect(inspector_panel_, &Inspector::ClipDepthEdited, this,
            [this](int value) { EditPlacementFieldOnDepth("Clip depth", QString::number(value)); });
    connect(inspector_panel_, &Inspector::FilterAdded, this, &Window::AddFilterOnDepth);
    connect(inspector_panel_, &Inspector::FilterRemoved, this, &Window::RemoveFilterOnDepth);
    connect(inspector_, &QTableWidget::itemChanged, this, &Window::ApplyFieldEdit);
    inspector_->setContextMenuPolicy(Qt::CustomContextMenu);
    connect(inspector_, &QTableWidget::customContextMenuRequested, this,
            [this](const QPoint& at) { ShowInspectorMenu(at); });

    timeline_ = new Timeline;
    timeline_->setObjectName("timeline");
    connect(timeline_, &Timeline::FrameChosen, this, &Window::SeekTo);
    connect(timeline_, &Timeline::DepthChosen, this, &Window::ChooseDepth);
    connect(timeline_, &Timeline::ScriptChosen, this, &Window::ShowScriptAt);
    connect(timeline_, &Timeline::DepthsChosen, this, &Window::ChooseDepths);
    connect(timeline_, &Timeline::MenuRequested, this, &Window::ShowTimelineMenu);
    connect(timeline_, &Timeline::KeyChosen, this, &Window::FocusKey);
    connect(timeline_, &Timeline::CameraAsked, this, [this] { commands_->Run("clip.camera"); });
    connect(timeline_, &Timeline::SpriteEntered, this, &Window::EnterSprite);
    connect(timeline_, &Timeline::LabelAsked, this, &Window::AddLabelAt);
    connect(timeline_, &Timeline::ZoomChanged, this, &Window::RefreshTimelineBar);
    connect(timeline_, &Timeline::ShowAllAsked, this, [this] { commands_->Run("depth.show_all"); });
    connect(timeline_, &Timeline::UnlockAllAsked, this,
            [this] { commands_->Run("depth.unlock_all"); });
    connect(timeline_, &Timeline::LabelRenameAsked, this, &Window::RenameLabel);
    connect(timeline_, &Timeline::KeysSelected, this, [this] {
        RefreshSelectionBar();
        RefreshStatus();
        RefreshEaseSection();
    });
    connect(timeline_, &Timeline::KeysShifted, this, &Window::ShiftSelectedKeys);
    connect(timeline_, &Timeline::KeysStretched, this, &Window::StretchSelectedKeysBy);
    connect(timeline_, &Timeline::SpanMoved, this, &Window::MoveSpanInTime);
    connect(timeline_, &Timeline::SpanTrimmed, this, &Window::TrimSpanOnTimeline);
    connect(timeline_, &Timeline::VisibilityToggled, this, &Window::ToggleHidden);
    connect(timeline_, &Timeline::LockToggled, this, &Window::ToggleLocked);
    connect(timeline_, &Timeline::SoloToggled, this, &Window::SoloDepth);
    connect(timeline_, &Timeline::DepthDragged, this,
            [this](uint16_t depth, uint16_t onto) { MoveSpanOntoDepth(depth, frame_, onto); });
    connect(timeline_, &Timeline::KeyMenuRequested, this, &Window::ShowKeyMenu);
    connect(timeline_, &Timeline::CharacterDropped, this, &Window::DropCharacterOnTimeline);
    connect(timeline_, &Timeline::LabelMoved, this, &Window::MoveLabelTo);
    graph_ = new GraphEditor;
    connect(graph_, &GraphEditor::FrameChosen, this, &Window::SeekTo);
    connect(graph_, &GraphEditor::KeyChosen, this, &Window::ChooseKey);
    connect(graph_, &GraphEditor::KeyMoved, this, &Window::ApplyGraphMove);
    connect(graph_, &GraphEditor::EaseEdited, this, &Window::ApplyGraphEase);
    auto* timeline_area = new QScrollArea;
    timeline_area->setWidget(timeline_);
    timeline_area->setWidgetResizable(true);
    QWidget* timeline_panel = BuildTimelinePanel(timeline_area);

    play_timer_ = new QTimer(this);
    connect(play_timer_, &QTimer::timeout, this, &Window::StepPlayback);

    resize_timer_ = new QTimer(this);
    resize_timer_->setSingleShot(true);
    resize_timer_->setInterval(kResizeDelayMs);
    connect(resize_timer_, &QTimer::timeout, this, &Window::ResizeViewport);
    connect(viewport_, &Viewport::Resized, this, [this](int, int) { resize_timer_->start(); });
    connect(viewport_, &Viewport::ZoomChanged, this, [this] {
        resize_timer_->start();
        RefreshStatus();
    });
    connect(viewport_, &Viewport::Picked, this, &Window::PickOnStage);
    connect(viewport_, &Viewport::Dragged, this, &Window::MoveOnStage);
    connect(viewport_, &Viewport::Reshaped, this, &Window::ReshapeOnStage);
    connect(viewport_, &Viewport::AnchorMoved, this, &Window::MoveAnchorOnStage);
    connect(viewport_, &Viewport::CharacterDropped, this, &Window::PlaceDroppedCharacter);
    connect(viewport_, &Viewport::DepthsBanded, this, &Window::ChooseDepths);
    connect(viewport_, &Viewport::EnterAsked, this, &Window::EnterSpriteAt);
    connect(viewport_, &Viewport::PlayAsked, this, [this] { commands_->Run("play.toggle"); });

    selection_bar_ = new SelectionBar(*commands_);
    popover_ = new Popover(this);
    notices_ = new Notices;
    stage_bar_ = new StageBar(*commands_);
    tool_strip_ = new ToolStrip(*commands_);
    connect(stage_bar_, &StageBar::ClipAsked, this, &Window::ChooseClip);
    connect(notices_, &Notices::UndoAsked, this, [this] { commands_->Run("edit.undo"); });
    start_ = new StartScreen(*commands_);
    connect(start_, &StartScreen::FileAsked, this, [this](const QString& path) {
        if (path.endsWith(".ifs", Qt::CaseInsensitive)) {
            OfferToSave([this, path](bool go) {
                if (go) OpenDocument(path);
            });
            return;
        }
        OpenProject(path);
    });
    auto* stage = new QWidget;
    auto* stage_layout = new QVBoxLayout(stage);
    stage_layout->setContentsMargins(0, 0, 0, 0);
    stage_layout->setSpacing(0);
    stage_layout->addWidget(stage_bar_);
    auto* under_bar = new QHBoxLayout;
    under_bar->setContentsMargins(0, 0, 0, 0);
    under_bar->setSpacing(0);
    under_bar->addWidget(tool_strip_);
    under_bar->addWidget(viewport_, 1);
    stage_layout->addLayout(under_bar, 1);
    stage_layout->addWidget(notices_);
    stage_layout->addWidget(selection_bar_);
    ads::CDockAreaWidget* centre = docks_->setCentralWidget(MakePanel(tr("Stage"), stage));
    QWidget* package_tabs = BuildPackageTabs();
    package_tabs->setMinimumWidth(kLeastSideWidth);
    ads::CDockWidget* package_dock = MakePanel(tr("Package"), package_tabs);
    ads::CDockAreaWidget* package_area =
        docks_->addDockWidget(ads::LeftDockWidgetArea, package_dock, centre);
    QWidget* library_panel = BuildLibraryPanel();
    library_panel->setMinimumWidth(kLeastSideWidth);
    ads::CDockWidget* library_dock = MakePanel(tr("Library"), library_panel);
    ads::CDockAreaWidget* library_area =
        docks_->addDockWidget(ads::BottomDockWidgetArea, library_dock, package_area);
    timeline_panel->setMinimumHeight(kLeastTimingHeight);
    timeline_dock_ = MakePanel(tr("Timeline"), timeline_panel);
    ads::CDockAreaWidget* timing_area =
        docks_->addDockWidget(ads::BottomDockWidgetArea, timeline_dock_);
    graph_dock_ = MakePanel(tr("Graph"), BuildGraphPanel());
    docks_->addDockWidget(ads::CenterDockWidgetArea, graph_dock_, timing_area);
    timeline_dock_->setAsCurrentTab();
    inspector_panel_->setMinimumWidth(kLeastInspectorWidth);
    ads::CDockWidget* inspector_dock = MakePanel(tr("Inspector"), inspector_panel_);
    ads::CDockAreaWidget* inspector_area =
        docks_->addDockWidget(ads::RightDockWidgetArea, inspector_dock);
    history_dock_ = MakePanel(tr("History"), BuildHistory());
    docks_->addDockWidget(ads::CenterDockWidgetArea, history_dock_, inspector_area);
    QWidget* inputs_panel = BuildInputsPanel();
    inputs_panel->setMinimumWidth(kLeastSideWidth);
    docks_->addDockWidget(ads::CenterDockWidgetArea, MakePanel(tr("Inputs"), inputs_panel),
                          inspector_area);
    inspector_dock->setAsCurrentTab();
    package_area->setDockAreaFlag(ads::CDockAreaWidget::HideSingleWidgetTitleBar, true);
    library_area->setDockAreaFlag(ads::CDockAreaWidget::HideSingleWidgetTitleBar, true);
    package_filter_->setObjectName("package_filter");
    library_filter_->setObjectName("library_filter");
    docks_->setSplitterSizes(centre, {kLeftColumnWidth, kStageWidth});
    docks_->setSplitterSizes(timing_area, {kStageShare, kTimelineShare});
    docks_->setSplitterSizes(package_area, {kPackageShare, kLibraryShare});
    docks_->setSplitterSizes(inspector_area, {kStageWidth, kInspectorWidth});

    busy_ = new Busy;
    connect(busy_, &Busy::StopAsked, this, &Window::StopFrames);
    centre_ = new QStackedWidget;
    centre_->setObjectName("centre_stack");
    centre_->addWidget(start_);
    centre_->addWidget(docks_);
    centre_->addWidget(busy_);
    script_ide_ = new ScriptIde;
    connect(script_ide_, &ScriptIde::CloseAsked, this, [this] { ShowScriptIde(false); });
    connect(script_ide_, &ScriptIde::ScriptChosen, this, &Window::ChooseIdeScript);
    connect(script_ide_, &ScriptIde::CompileAsked, this, &Window::CompileIdeScript);
    connect(script_ide_, &ScriptIde::NameChosen, this, &Window::GoToName);
    centre_->addWidget(script_ide_);
    setCentralWidget(centre_);
}

void Window::OpenDropped(const QString& path) {
    if (path.isEmpty()) {
        ReportProblem(tr("Only a file or a folder can be dropped here"));
        return;
    }
    if (path.endsWith(".ifs", Qt::CaseInsensitive)) {
        OfferToSave([this, path](bool go) {
            if (go) OpenDocument(path);
        });
        return;
    }
    if (QFileInfo(path).isDir()) {
        OpenProject(path);
        return;
    }
    ReportProblem(tr("%1 is neither an IFS nor a project folder").arg(path));
}

void Window::dragEnterEvent(QDragEnterEvent* event) {
    if (event->mimeData()->hasUrls()) event->acceptProposedAction();
}

void Window::dropEvent(QDropEvent* event) {
    const QList<QUrl> urls = event->mimeData()->urls();
    if (urls.isEmpty()) return;
    event->acceptProposedAction();
    OpenDropped(urls.front().toLocalFile());
}

void Window::ChooseGameDirectory() {
    QSettings settings;
    const QString start = settings.value(kGameDirKey).toString();
    const QString dir =
        QFileDialog::getExistingDirectory(this, tr("Choose the game install"), start);
    if (dir.isEmpty()) return;
    settings.setValue(kGameDirKey, dir);
    AskGameBuild();
    StartHost(dir);
    RefreshStartScreen();
}

void Window::StartHost(const QString& game_dir) {
    if (QSettings().value(kGameBuildKey).toString().isEmpty()) {
        statusBar()->showMessage(tr("Choose the game version under File > Choose game version "
                                    "to see the stage"));
        RefreshStatus();
        return;
    }
    if (const std::optional<QString> refused = HostRefusal(game_dir)) {
        StopHost();
        ReportProblem(*refused);
        RefreshStatus();
        RefreshState();
        return;
    }
    const std::vector<std::string> search = {
        QApplication::applicationDirPath().toStdString(),
        QDir(QApplication::applicationDirPath() + "/../build").absolutePath().toStdString()};
    const std::string host_exe = FindPreviewHost(search);
    if (host_exe.empty()) {
        ReportProblem(tr("preview_host.exe was not found next to the editor"));
        return;
    }
    statusBar()->showMessage(tr("Starting the preview host..."));
    host_busy_ = true;
    JobStarted();
    RefreshState();
    Jobs::Start<QString>(
        this, pool_,
        [this, host_exe, dir = game_dir.toStdString(),
         build = TargetBuild()](QPromise<QString>& promise) {
            const auto started = host_.Start(host_exe, dir, build);
            promise.addResult(started ? QString() : QString::fromStdString(started.error()));
        },
        [this](const QString& refusal) {
            host_busy_ = false;
            JobFinished();
            if (!refusal.isEmpty()) {
                ReportProblem(refusal);
                RefreshStatus();
                RefreshState();
                return;
            }
            statusBar()->clearMessage();
            RefreshStatus();
            RefreshState();
            DrawBackground(background_action_->isChecked());
            if (!animation_name_.empty()) ShowAnimation(animation_name_);
            RefreshStartScreen();
        });
}

void Window::FillTree() {
    filling_tree_ = true;
    package_tree_->clear();
    AddNodes(file_->Nodes(), package_tree_, nullptr);
    for (int column = 0; column < package_tree_->columnCount(); column++)
        package_tree_->resizeColumnToContents(column);
    ApplyFilter(*package_tree_, package_filter_->text());
    FillAnimationRows();
    FillImageRows();
    filling_tree_ = false;
}

void Window::FillInspector(const std::vector<Document::InspectedRow>& rows) {
    filling_inspector_ = true;
    inspector_->clearContents();
    inspector_->setRowCount(static_cast<int>(rows.size()));
    for (std::size_t row = 0; row < rows.size(); row++) {
        const Document::InspectedRow& shown = rows[row];
        auto* name = new QTableWidgetItem(QString::fromStdString(shown.field.name));
        name->setFlags(Qt::ItemIsEnabled);
        auto* value = new QTableWidgetItem(QString::fromStdString(shown.field.value));
        value->setData(kEditsRole, static_cast<int>(shown.edits));
        value->setFlags(shown.edits == Document::EditTarget::None
                            ? Qt::ItemIsEnabled
                            : Qt::ItemIsEnabled | Qt::ItemIsSelectable | Qt::ItemIsEditable);
        inspector_->setItem(static_cast<int>(row), 0, name);
        inspector_->setItem(static_cast<int>(row), 1, value);
    }
    inspector_->resizeColumnToContents(0);
    filling_inspector_ = false;
}

std::vector<Document::InspectedRow>
Window::ReadOnlyRows(const std::vector<Document::Field>& fields) {
    std::vector<Document::InspectedRow> rows;
    rows.reserve(fields.size());
    for (const Document::Field& field : fields)
        rows.push_back(Document::InspectedRow{.field = field, .edits = Document::EditTarget::None});
    return rows;
}

void Window::ShowSelectedEntry() {
    const QList<QTreeWidgetItem*> selected = package_tree_->selectedItems();
    if (selected.isEmpty() || !file_) {
        FillInspector({});
        return;
    }
    const QString path = selected.front()->data(0, kPathRole).toString();
    const auto details = file_->Describe(path.toStdString());
    if (!details) {
        FillInspector(ReadOnlyRows({Document::Field{.name = "Problem", .value = details.error()}}));
        return;
    }
    depth_.reset();
    FillInspector(ReadOnlyRows(Document::Fields(*details)));
    if (details->role != Document::Role::Animation) return;
    animation_path_ = path.toStdString();
    ShowAnimation(details->name);
}

void Window::ChooseDepth(uint32_t depth) {
    depth_ = depth;
    selected_depths_ = {static_cast<uint16_t>(depth)};
    ShowFrame();
}

void Window::ChooseDepths(std::vector<uint16_t> depths) {
    if (depths.empty()) {
        depth_.reset();
    } else {
        depth_ = depths.back();
    }
    selected_depths_ = std::move(depths);
    ShowFrame();
}

void Window::ShowFrame() {
    if (!file_ || animation_path_.empty()) return;
    const auto animation = file_->ReadAnimation(animation_path_);
    if (!animation) {
        ReportOnce(QString::fromStdString(animation.error()));
        return;
    }
    const Document::AuthoredDepth* owned =
        depth_ ? AuthoredAt(static_cast<uint16_t>(*depth_), frame_) : nullptr;
    ShowKeysForDepth(owned);
    timeline_->SelectDepths(SelectedDepths());
    RefreshStatus();
    RefreshSelectionBar();
    ShowStageStatus(*animation);
    ShowInspectorSubject(*animation);
    FillInspector(Document::InspectFrame(
        *animation, Document::Selection{
                        .depth = depth_ ? std::optional<uint16_t>(static_cast<uint16_t>(*depth_))
                                        : std::nullopt,
                        .frame = frame_,
                        .owned = owned,
                        .key_property = key_property_.toStdString(),
                        .key_frame = key_frame_,
                        .clip = clip_}));
    UpdateOutlines(*animation);
}

bool Window::EditAnimation(const QString& name, const AnimationChange& change) {
    if (!file_ || animation_path_.empty()) return false;
    StopPlayback();
    auto animation = file_->ReadAnimation(animation_path_);
    if (!animation) {
        ReportOnce(QString::fromStdString(animation.error()));
        return false;
    }
    const auto changed = change(*animation);
    if (!changed) {
        ReportProblem(QString::fromStdString(changed.error()));
        ShowFrame();
        return false;
    }
    Document::File before = *file_;
    const auto written = file_->WriteAnimation(animation_path_, *animation);
    if (!written) {
        ReportProblem(QString::fromStdString(written.error()));
        ShowFrame();
        return false;
    }
    history_.Record(name.toStdString(),
                    Document::Snapshot{.file = std::move(before), .authored = authored_});
    RefreshState();
    Reload();
    ShowFrame();
    return true;
}

void Window::ApplyFieldEdit(QTableWidgetItem* item) {
    if (filling_inspector_ || item == nullptr || item->column() != 1) return;
    if (!file_ || animation_path_.empty()) return;
    const QTableWidgetItem* name = inspector_->item(item->row(), 0);
    if (name == nullptr) return;
    const auto edits = static_cast<Document::EditTarget>(item->data(kEditsRole).toInt());
    const std::string field = name->text().toStdString();
    const std::string value = item->text().toStdString();
    const uint32_t frame = frame_;
    const Document::ClipId clip = clip_;

    if (edits == Document::EditTarget::KeyFilter) {
        if (!ApplyKeyFilterEdit(name->text(), item->text())) ShowFrame();
        return;
    }
    if (edits == Document::EditTarget::KeyValue) {
        if (!ApplyKeyEdit(item->text())) ShowFrame();
        return;
    }
    if (edits == Document::EditTarget::Camera) {
        EditAnimation(tr("%1 on frame %2").arg(name->text()).arg(frame),
                      [clip, field, value, frame](AfpAnimation::Animation& animation) {
                          return Document::EditCameraField(animation, clip, frame, field, value);
                      });
        return;
    }
    if (edits == Document::EditTarget::Animation) {
        EditAnimation(name->text(), [field, value](AfpAnimation::Animation& animation) {
            return Document::SetAnimationSetting(animation, field, value);
        });
        return;
    }
    if (edits == Document::EditTarget::FrameCallArgument) {
        const std::optional<std::size_t> argument = Document::CallArgumentIndex(field);
        if (!argument) return;
        const std::size_t index = *argument;
        EditAnimation(tr("%1 on frame %2").arg(name->text()).arg(frame),
                      [clip, index, value, frame](AfpAnimation::Animation& animation) {
                          return Document::EditFrameCallArgument(animation, clip, frame, index,
                                                                 value);
                      });
        return;
    }
    if (!depth_) return;
    const uint16_t depth = static_cast<uint16_t>(*depth_);
    if (edits == Document::EditTarget::CallArgument) {
        const std::optional<std::size_t> argument = Document::CallArgumentIndex(field);
        if (!argument) return;
        const std::size_t index = *argument;
        EditAnimation(tr("%1 on depth %2").arg(name->text()).arg(*depth_),
                      [clip, index, value, depth, frame](AfpAnimation::Animation& animation) {
                          return Document::EditCallArgument(animation, clip, depth, frame, index,
                                                            value);
                      });
        return;
    }
    if (edits != Document::EditTarget::Placement) return;
    EditAnimation(tr("%1 on depth %2").arg(name->text()).arg(*depth_),
                  [clip, field, value, depth, frame](AfpAnimation::Animation& animation) {
                      return Document::EditPlacementField(animation, clip, depth, frame, field,
                                                          value);
                  });
}

bool Window::EditDocument(const QString& name, const DocumentChange& change) {
    if (!file_) return false;
    StopPlayback();
    Document::File before = *file_;
    const QStringList shape = PackageShape(*file_);
    const auto changed = change(*file_);
    if (!changed) {
        file_ = std::move(before);
        ReportProblem(QString::fromStdString(changed.error()));
        return false;
    }
    history_.Record(name.toStdString(),
                    Document::Snapshot{.file = std::move(before), .authored = authored_});
    RefreshState();
    if (PackageShape(*file_) != shape) ReloadRows();
    FillTree();
    Reload();
    return true;
}

void Window::CloseAnimation() {
    animation_name_.clear();
    animation_path_.clear();
    depth_.reset();
    frame_count_ = 0;
    frame_ = 0;
    RefreshState();
    viewport_->ShowMessage(tr("No animation selected"));
    timeline_->Clear();
    library_->clear();
}

void Window::SelectEntry(const QString& path) {
    QTreeWidgetItem* item = ItemForPath(package_tree_, path);
    if (item != nullptr) package_tree_->setCurrentItem(item);
}

void Window::ShowPackageMenu(const QPoint& where) {
    if (!file_) return;
    const QList<QTreeWidgetItem*> selected = package_tree_->selectedItems();
    const QString path =
        selected.isEmpty() ? QString() : selected.front()->data(0, kPathRole).toString();
    const auto details =
        path.isEmpty()
            ? Support::Expected<Document::Details, std::string>(Support::Unexpected(std::string()))
            : file_->Describe(path.toStdString());
    const bool is_image = details && details->role == Document::Role::Texture;
    const bool is_animation = details && details->role == Document::Role::Animation;
    const QString name = details ? QString::fromStdString(details->name) : QString();

    QMenu menu(this);
    QAction* new_animation = menu.addAction(tr("New animation..."));
    QAction* add_image = menu.addAction(tr("Add an image from a file..."));
    QAction* own_image =
        project_ ? menu.addAction(tr("Add an image the project owns...")) : nullptr;
    QAction* save_image = is_image ? menu.addAction(tr("Save %1 as PNG...").arg(name)) : nullptr;
    const QString replace_text =
        is_image ? tr("Replace %1 with a picture...") : tr("Replace %1...");
    QAction* replace = path.isEmpty() ? nullptr : menu.addAction(replace_text.arg(name));
    QAction* rename = is_animation ? menu.addAction(tr("Rename %1...").arg(name)) : nullptr;
    QAction* duplicate = is_animation ? menu.addAction(tr("Duplicate %1...").arg(name)) : nullptr;
    QAction* tidy =
        is_animation ? menu.addAction(tr("Remove unused definitions from %1").arg(name)) : nullptr;
    QAction* remove = path.isEmpty() ? nullptr : menu.addAction(tr("Remove %1").arg(name));
    const QAction* chosen = menu.exec(where);
    if (chosen == nullptr) return;

    if (chosen == new_animation) {
        AddNewAnimation();
        return;
    }
    if (chosen == own_image) {
        AddProjectImage();
        return;
    }
    if (chosen == save_image) {
        SaveImageAs(name);
        return;
    }
    if (chosen == add_image) {
        AddImageFromFile();
        return;
    }
    if (chosen == replace && is_image) {
        ReplaceImageWithPicture(name);
        return;
    }
    if (chosen == replace) {
        const QString file = QFileDialog::getOpenFileName(this, tr("Replace an entry"), QString());
        if (file.isEmpty()) return;
        std::vector<uint8_t> bytes = ReadFileBytes(file);
        if (bytes.empty()) {
            ReportProblem(tr("%1 is empty or cannot be read").arg(file));
            return;
        }
        const std::string target = path.toStdString();
        EditDocument(tr("Replace %1").arg(name), [target, bytes](Document::File& document) {
            return document.ReplaceEntry(target, bytes);
        });
        return;
    }
    if (chosen == rename) {
        RenameAnimationEntry(path.toStdString(), name);
        return;
    }
    if (chosen == duplicate) {
        DuplicateAnimationEntry(path.toStdString(), name);
        return;
    }
    if (chosen == tidy) {
        RemoveUnusedDefinitionsFrom(path.toStdString(), name);
        return;
    }
    if (chosen == remove && is_animation) {
        RemoveAnimation(path.toStdString(), name);
        return;
    }
    if (chosen == remove) {
        const std::string target = path.toStdString();
        const std::string logical = name.toStdString();
        EditDocument(
            tr("Remove %1").arg(name), [target, logical, is_image](Document::File& document) {
                return is_image ? document.RemoveImage(logical) : document.RemoveEntry(target);
            });
    }
}

void Window::Undo() {
    if (!file_) return;
    auto restored = history_.Undo(Document::Snapshot{.file = *file_, .authored = authored_});
    if (!restored) return;
    file_ = std::move(restored->file);
    authored_ = std::move(restored->authored);
    SaveProject();
    ShowRestored();
}

void Window::Redo() {
    if (!file_) return;
    auto restored = history_.Redo(Document::Snapshot{.file = *file_, .authored = authored_});
    if (!restored) return;
    file_ = std::move(restored->file);
    authored_ = std::move(restored->authored);
    SaveProject();
    ShowRestored();
}

void Window::ShowRestored() {
    RefreshState();
    ShowFrame();
    Reload();
}

void Window::ResizeViewport() {
    if (!host_.Running() || animation_name_.empty()) return;
    if (host_busy_) {
        resize_timer_->start();
        return;
    }
    const QSize fitted = viewport_->FittedSize(viewport_->size());
    const auto resized =
        host_.Resize(static_cast<uint32_t>(fitted.width()), static_cast<uint32_t>(fitted.height()));
    if (!resized) {
        ReportOnce(QString::fromStdString(resized.error()));
        return;
    }
    RenderFrame();
}

void Window::RenderFrame() {
    QElapsedTimer rendering;
    rendering.start();
    auto read = ReadFrame();
    render_ms_ = rendering.elapsed();
    if (!read) {
        ReportOnce(QString::fromStdString(read.error()));
        return;
    }
    const PreviewClient::Frame* frame = &read->frame;
    stage_size_ =
        QSize(static_cast<int>(frame->stage_width), static_cast<int>(frame->stage_height));
    viewport_->ShowFrame(std::move(read->image), stage_size_);
    const QSize shown(static_cast<int>(frame->width), static_cast<int>(frame->height));
    if (shown != viewport_->FittedSize(viewport_->size())) resize_timer_->start();
    timeline_->SetFrame(frame->frame);
    RefreshStatus();
    last_error_.clear();
    if (onion_action_ != nullptr && onion_action_->isChecked() && !Playing())
        ShowGhostsAround(frame->frame);
}

void Window::RefreshState() {
    shape_bounds_path_.clear();
    undo_action_->setEnabled(history_.CanUndo());
    redo_action_->setEnabled(history_.CanRedo());
    undo_action_->setText(history_.CanUndo()
                              ? tr("&Undo %1").arg(QString::fromStdString(history_.UndoName()))
                              : tr("&Undo"));
    redo_action_->setText(history_.CanRedo()
                              ? tr("&Redo %1").arg(QString::fromStdString(history_.RedoName()))
                              : tr("&Redo"));
    FillHistory();
    RefreshTopBar();
    RefreshStatus();
    if (!file_) {
        setWindowTitle(tr("IFS Editor"));
        return;
    }
    const QString name = QFileInfo(document_path_).fileName();
    const QString shown =
        project_ ? tr("%1 in %2").arg(name, QFileInfo(project_folder_).fileName()) : name;
    setWindowTitle(history_.Saved() ? tr("IFS Editor - %1").arg(shown)
                                    : tr("IFS Editor - %1 (unsaved)").arg(shown));
}

void Window::ReportProblem(const QString& what) {
    QMessageBox::warning(this, tr("IFS Editor"), what);
}

void Window::ReportOnce(const QString& what) {
    statusBar()->showMessage(what);
    if (what == last_error_) return;
    last_error_ = what;
    ReportProblem(what);
}

void Window::closeEvent(QCloseEvent* event) {
    if (closing_) {
        SaveLayout(*this, *docks_);
        host_.Stop();
        QMainWindow::closeEvent(event);
        return;
    }
    event->ignore();
    OfferToSave([this](bool go) {
        if (!go) return;
        closing_ = true;
        close();
    });
}

}
