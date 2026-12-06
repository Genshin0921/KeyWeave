#define NOMINMAX
#include "keyweave_dock.h"
#include <obs-frontend-api.h>
#include <QtCore/qglobal.h>
// Qt 6.5 uses MSVC's legacy checked-iterator wrappers, removed in VS 2026.
// The Qt templates already bound these ranges; use the standard pointer path.
#if defined(_MSC_VER) && _MSC_VER >= 1950 && QT_VERSION < QT_VERSION_CHECK(6, 6, 0)
#undef QT_MAKE_CHECKED_ARRAY_ITERATOR
#undef QT_MAKE_UNCHECKED_ARRAY_ITERATOR
#define QT_MAKE_CHECKED_ARRAY_ITERATOR(x,n) (x)
#define QT_MAKE_UNCHECKED_ARRAY_ITERATOR(x) (x)
#endif
#include <QApplication>
#include <QCheckBox>
#include <QComboBox>
#include <QDialog>
#include <QDockWidget>
#include <QDoubleSpinBox>
#include <QEvent>
#include <QFileDialog>
#include <QFormLayout>
#include <QGroupBox>
#include <QLabel>
#include <QLineEdit>
#include <QPointer>
#include <QPushButton>
#include <QScreen>
#include <QScrollArea>
#include <QSignalBlocker>
#include <QSpinBox>
#include <QTimer>
#include <QVBoxLayout>
#include <QWindow>
#include <algorithm>
#include <cstring>
#include <functional>
#include <vector>

namespace {
constexpr char DockId[]="keyweave-camera-settings";
constexpr char DockTitle[]="织影抠像设置";
const char *cameraId{};

struct Entry {
    QString id, name;
    bool operator==(const Entry &other) const { return id==other.id&&name==other.name; }
};
using Entries=std::vector<Entry>;

Entries cameras() {
    Entries found;
    obs_enum_sources([](void *context,obs_source_t *source) {
        const auto *type=obs_source_get_id(source);
        if(type&&std::strcmp(type,cameraId)==0&&!obs_source_removed(source)&&obs_obj_get_data(source)) {
            static_cast<Entries*>(context)->push_back({
                QString::fromUtf8(obs_source_get_uuid(source)),
                QString::fromUtf8(obs_source_get_name(source))
            });
        }
        return true;
    },&found);
    std::sort(found.begin(),found.end(),[](const Entry &a,const Entry &b){
        int order=QString::localeAwareCompare(a.name,b.name);
        return order==0?a.id<b.id:order<0;
    });
    return found;
}

void center_on_obs(QWidget *window,QWidget *main) {
    QScreen *screen=main->screen();
    if(!screen)return;
    const QRect area=screen->availableGeometry();
    const QRect frame=window->frameGeometry();
    const QPoint center=main->frameGeometry().intersected(area).center();
    const int x=std::clamp(center.x()-frame.width()/2,area.left(),std::max(area.left(),area.right()-frame.width()+1));
    const int y=std::clamp(center.y()-frame.height()/2,area.top(),std::max(area.top(),area.bottom()-frame.height()+1));
    // QWidget::move takes the top-left of the top-level frame.
    if(!frame.isEmpty())window->move(x,y);
}

class SettingsPanel final : public QWidget {
    QComboBox *picker;
    QWidget *formBody{};
    QScrollArea *scroll;
    QLabel *status;
    QPushButton *calibrate;
    QTimer *timer;
    QPointer<QWidget> main;
    Entries sources;
    QString boundId;
    bool firstFloatingShow=true;

    OBSSourceAutoRelease source(const QString &uuid) {
        return uuid.isEmpty()?nullptr:obs_get_source_by_uuid(uuid.toUtf8().constData());
    }

    void edit(const QString &uuid,const QByteArray &key,const std::function<void(obs_data_t*,const char*)> &write) {
        auto target=source(uuid);
        if(!target||obs_source_removed(target)||!obs_obj_get_data(target))return;
        OBSDataAutoRelease patch=obs_data_create();
        write(patch,key.constData());
        keyweave_camera_apply(target,patch);
        obs_frontend_save();
    }

    void reload_controls() {
        // No child editor pins a source: deletion and collection switches stay safe.
        auto *old=scroll->takeWidget();
        if(old){old->hide();old->deleteLater();}
        formBody=new QWidget;
        scroll->setWidget(formBody);
        auto *layout=new QVBoxLayout(formBody);
        layout->setContentsMargins(4,4,4,4);
        boundId=picker->currentData().toString();
        const QString uuid=boundId;
        auto target=source(uuid);
        OBSDataAutoRelease data=target?keyweave_camera_settings(target):nullptr;
        calibrate->setEnabled(bool(data));
        if(!data){
            status->setText(QStringLiteral("请先在 OBS 中添加「织影摄像头」来源。"));
            return;
        }
        auto *schema=keyweave_camera_schema();
        QFormLayout *form=nullptr;
        QString currentGroup;
        for(auto *p=obs_properties_first(schema);p;obs_property_next(&p)) {
            const QByteArray key=obs_property_name(p);
            QString group=QStringLiteral("参考图与降噪");
            if(key.startsWith("spill_")||key.startsWith("multiply_")||key=="disable_spill"||
               key=="gamma"||key=="gain"||key=="saturation"||key=="constants"||key=="spillAlphaCtrlLevel")
                group=QStringLiteral("溢色与颜色");
            else if(key.startsWith("edge_"))group=QStringLiteral("边缘细化");
            else if(key=="red_weight"||key=="other_weight"||key.startsWith("clip_")||key=="blue_screen"||key=="enable_ss")
                group=QStringLiteral("幕布与遮罩");
            if(group!=currentGroup) {
                // Own the groups by category; adjacent groups are ordered by
                // first appearance in the schema, not by widget object lifetime.
                auto *box=formBody->findChild<QGroupBox*>(group,Qt::FindDirectChildrenOnly);
                if(!box){box=new QGroupBox(group,formBody);box->setObjectName(group);layout->addWidget(box);}
                form=qobject_cast<QFormLayout*>(box->layout());
                if(!form) {
                    form=new QFormLayout(box);
                    form->setRowWrapPolicy(QFormLayout::WrapLongRows);
                    form->setFieldGrowthPolicy(QFormLayout::AllNonFixedFieldsGrow);
                    form->setFormAlignment(Qt::AlignHCenter|Qt::AlignTop);
                }
                currentGroup=group;
            }
            const auto label=QString::fromUtf8(obs_property_description(p));
            switch(obs_property_get_type(p)) {
            case OBS_PROPERTY_BOOL: {
                auto *field=new QCheckBox(label);
                field->setObjectName(QString::fromUtf8(key));
                field->setChecked(obs_data_get_bool(data,key));
                form->addRow(field);
                connect(field,&QCheckBox::toggled,this,[=](bool value){
                    edit(uuid,key,[=](obs_data_t *d,const char *k){obs_data_set_bool(d,k,value);});
                });
                break;
            }
            case OBS_PROPERTY_INT: {
                auto *field=new QSpinBox;
                field->setObjectName(QString::fromUtf8(key));
                field->setRange(obs_property_int_min(p),obs_property_int_max(p));
                field->setSingleStep(obs_property_int_step(p));
                field->setValue(int(obs_data_get_int(data,key)));
                field->setKeyboardTracking(false);
                form->addRow(label,field);
                connect(field,&QSpinBox::valueChanged,this,[=](int value){
                    edit(uuid,key,[=](obs_data_t *d,const char *k){obs_data_set_int(d,k,value);});
                });
                break;
            }
            case OBS_PROPERTY_FLOAT: {
                auto *field=new QDoubleSpinBox;
                field->setObjectName(QString::fromUtf8(key));
                field->setRange(obs_property_float_min(p),obs_property_float_max(p));
                field->setSingleStep(obs_property_float_step(p));
                field->setValue(obs_data_get_double(data,key));
                field->setKeyboardTracking(false);
                form->addRow(label,field);
                connect(field,&QDoubleSpinBox::valueChanged,this,[=](double value){
                    edit(uuid,key,[=](obs_data_t *d,const char *k){obs_data_set_double(d,k,value);});
                });
                break;
            }
            case OBS_PROPERTY_PATH: {
                auto *field=new QLineEdit;
                field->setObjectName(QString::fromUtf8(key));
                field->setText(QString::fromUtf8(obs_data_get_string(data,key)));
                field->setAccessibleName(label);
                field->setPlaceholderText(QStringLiteral("未导入"));
                auto *choose=new QPushButton(QStringLiteral("浏览…"));
                auto *clear=new QPushButton(QStringLiteral("清除"));
                auto *row=new QWidget;
                auto *buttons=new QHBoxLayout(row);
                buttons->setContentsMargins(0,0,0,0);
                buttons->addWidget(field,1);
                buttons->addWidget(choose);
                buttons->addWidget(clear);
                form->addRow(label,row);
                const auto commit=[=]{
                    const QByteArray path=field->text().toUtf8();
                    edit(uuid,key,[&](obs_data_t *d,const char *k){obs_data_set_string(d,k,path.constData());});
                };
                const auto filter=QString::fromUtf8(obs_property_path_filter(p));
                connect(field,&QLineEdit::editingFinished,this,commit);
                connect(clear,&QPushButton::clicked,this,[=]{field->clear();commit();});
                connect(choose,&QPushButton::clicked,this,[=]{
                    const QPointer<QLineEdit> guard=field;
                    const auto path=QFileDialog::getOpenFileName(this,QStringLiteral("导入幕布参考图"),field->text(),filter);
                    if(guard&&!path.isEmpty()&&boundId==uuid){field->setText(path);commit();}
                });
                break;
            }
            default: break;
            }
        }
        obs_properties_destroy(schema);
        layout->addStretch();
        status->setText(QString::fromUtf8(keyweave_camera_status(target).c_str()));
    }

    void refresh() {
        auto live=cameras();
        if(live!=sources) {
            const auto selected=picker->currentData().toString();
            const QSignalBlocker block(picker);
            picker->clear();
            for(const auto &e:live)picker->addItem(e.name,e.id);
            picker->setEnabled(!live.empty());
            int index=picker->findData(selected);
            if(index>=0)picker->setCurrentIndex(index);
            sources=std::move(live);
        }
        if(boundId!=picker->currentData().toString()){reload_controls();return;}
        if(auto target=source(boundId))
            status->setText(QString::fromUtf8(keyweave_camera_status(target).c_str()));
    }

    bool eventFilter(QObject *object,QEvent *event) override {
        // Match OBS's actual properties dialog and localized title; don't move
        // unrelated source dialogs, plugin dialogs, or scene transforms.
        if(main&&event->type()==QEvent::Show) {
            auto *dialog=qobject_cast<QDialog*>(object);
            if(dialog&&dialog->inherits("OBSBasicProperties")&&!dialog->property("keyweaveCentered").toBool()) {
                const auto title=QString::fromUtf8(obs_frontend_get_locale_string("Basic.PropertiesWindow"));
                if(title.contains(QStringLiteral("%1")))
                    for(const auto &e:cameras())if(dialog->windowTitle()==title.arg(e.name)) {
                        dialog->setProperty("keyweaveCentered",true);
                        QTimer::singleShot(0,dialog,[window=QPointer<QDialog>(dialog),parent=main]{
                            if(window&&parent&&window->isVisible())center_on_obs(window,parent);
                        });
                        break;
                    }
            }
        }
        return QWidget::eventFilter(object,event);
    }
    void showEvent(QShowEvent *event) override {
        QWidget::showEvent(event);
        refresh();
        timer->start();
        if(firstFloatingShow)
            if(auto *dock=qobject_cast<QDockWidget*>(parentWidget());dock&&dock->isFloating()) {
                QTimer::singleShot(0,this,[this,d=QPointer<QDockWidget>(dock)]{
                    if(firstFloatingShow&&main&&d&&d->isFloating()&&d->isVisible()&&d->screen()) {
                        firstFloatingShow=false;
                        const QRect area=d->screen()->availableGeometry();
                        if(d->width()<340||d->height()<450) {
                            // OBS initially sizes a new floating dock to its minimum hint.
                            // Give the panel a useful first size; preserve a larger saved size.
                            d->resize(std::min(420,area.width()-24),std::min(650,area.height()-48));
                            center_on_obs(d,main);
                        }
                    }
                });
            }
    }
    void hideEvent(QHideEvent *event) override {
        timer->stop();
        QWidget::hideEvent(event);
    }
public:
    QSize sizeHint() const override {return {420,610};}
    explicit SettingsPanel(QWidget *window):main(window) {
        setObjectName(QStringLiteral("keyweave-settings-panel"));
        setMinimumSize(285,260);
        auto *layout=new QVBoxLayout(this);
        picker=new QComboBox;
        picker->setObjectName(QStringLiteral("keyweave-camera-selector"));
        auto *heading=new QLabel(QStringLiteral("摄像头来源"));
        heading->setBuddy(picker);
        layout->addWidget(heading);
        layout->addWidget(picker);
        calibrate=new QPushButton(QStringLiteral("生成并保存幕布参考图"));
        calibrate->setObjectName(QStringLiteral("keyweave-calibrate"));
        layout->addWidget(calibrate);
        status=new QLabel;
        status->setWordWrap(true);
        layout->addWidget(status);
        scroll=new QScrollArea;
        scroll->setWidgetResizable(true);
        layout->addWidget(scroll,1);
        timer=new QTimer(this);
        timer->setInterval(500);
        connect(timer,&QTimer::timeout,this,[this]{refresh();});
        connect(picker,&QComboBox::currentIndexChanged,this,[this]{reload_controls();});
        connect(calibrate,&QPushButton::clicked,this,[this]{
            if(auto selected=source(boundId)){
                keyweave_camera_calibrate(selected);
                refresh();
            }
        });
        reload_controls();
        qApp->installEventFilter(this);
    }
    ~SettingsPanel() override { if(qApp)qApp->removeEventFilter(this); }
};

QPointer<SettingsPanel> panel;
bool listening=false;
void register_panel() {
    if(panel)return;
    auto *main=static_cast<QWidget*>(obs_frontend_get_main_window());
    if(!main||!qApp)return;
    auto *widget=new SettingsPanel(main);
    if(obs_frontend_add_dock_by_id(DockId,DockTitle,widget)) {
        panel=widget;
        blog(LOG_INFO,"[classic-camera] KeyWeave settings dock registered");
    } else {
        delete widget;
        blog(LOG_WARNING,"[classic-camera] Could not register KeyWeave settings dock");
    }
}
void frontend_event(enum obs_frontend_event event,void *) {
    if(event==OBS_FRONTEND_EVENT_FINISHED_LOADING)register_panel();
    if(event==OBS_FRONTEND_EVENT_EXIT)keyweave_remove_dock();
}
}

void keyweave_register_dock(const char *sourceId) {
    cameraId=sourceId;
    if(!qApp)return;
    if(!listening){obs_frontend_add_event_callback(frontend_event,nullptr);listening=true;}
    register_panel();
}

void keyweave_remove_dock() {
    if(listening){obs_frontend_remove_event_callback(frontend_event,nullptr);listening=false;}
    if(panel&&obs_frontend_get_main_window())obs_frontend_remove_dock(DockId);
    panel=nullptr;
}
