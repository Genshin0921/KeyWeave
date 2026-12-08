#define NOMINMAX
#include "keyweave_dock.h"
#include "../version.h"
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
#include <QDialogButtonBox>
#include <QImage>
#include <QPainter>
#include <QMouseEvent>
#include <QMessageBox>
#include <QWheelEvent>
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
#include <QRadioButton>
#include <QHBoxLayout>
#include <QScreen>
#include <QScrollArea>
#include <QScrollBar>
#include <QStandardPaths>
#include <QSignalBlocker>
#include <QSpinBox>
#include <QSlider>
#include <QTransform>
#include <QTimer>
#include <QVBoxLayout>
#include <QWindow>
#include <algorithm>
#include <array>
#include <QPolygonF>
#include "calibration_editor.hpp"
#include "advanced_dialog.hpp"
#include "protection_picker.hpp"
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

// Ignore wheel edits; the wheel should scroll the pane, not change a setting.
template<class Base> class ClickEdit : public Base {
    void wheelEvent(QWheelEvent *e) override {e->ignore();}
};

using keyweave_protection::Lines;
using keyweave_protection::LineKeys;
using keyweave_protection::LegacyKeys;
using keyweave_protection::ProtectPicker;

void calibration_window(QWidget *parent,obs_source_t *target) {
    if(!target||obs_source_removed(target))return;
    OBSSource retained(target);
    keyweave_calibration::Backend b;
    b.request=[&]{keyweave_camera_request_preview(retained,true);};
    b.cancel=[&]{keyweave_camera_cancel_preview(retained);};
    b.take=[&]{
        uint32_t w=0,h=0;
        auto bytes=keyweave_camera_take_preview(retained,w,h);
        if(w!=empty_calibration::width||h!=empty_calibration::height)bytes.clear();
        return bytes;
    };
    b.commit=[&](const auto &plate){return keyweave_camera_commit_plate(retained,plate);};
    b.publication=[] { return 1; };
    OBSDataAutoRelease data=keyweave_camera_settings(retained);
    if(data&&obs_data_get_bool(data,"blue_screen"))b.screen=empty_calibration::Screen::Blue;
    keyweave_calibration::edit(parent,std::move(b));
}

class SettingsPanel final : public QWidget {
    QComboBox *picker;
    QWidget *formBody{};
    QScrollArea *scroll;
    QLabel *status;
    QPushButton *calibrate,*keyToggle;
    QTimer *timer;
    QPointer<QWidget> main;
    Entries sources;
    QString boundId;
    bool firstFloatingShow=true;

    OBSSourceAutoRelease source(const QString &uuid) {
        return uuid.isEmpty()?nullptr:obs_get_source_by_uuid(uuid.toUtf8().constData());
    }

    void edit(const QString &uuid,const QByteArray &key,const std::function<void(obs_data_t*,const char*)> &write,bool persist=true) {
        auto target=source(uuid);
        if(!target||obs_source_removed(target)||!obs_obj_get_data(target))return;
        OBSDataAutoRelease patch=obs_data_create();
        write(patch,key.constData());
        keyweave_camera_apply(target,patch);
        if(persist)obs_frontend_save();
    }

    void set_key_button(bool enabled) {
        QSignalBlocker block(keyToggle);
        keyToggle->setChecked(enabled);
        keyToggle->setText(enabled?QStringLiteral("关闭抠像（显示原始画面）"):QStringLiteral("开启抠像（恢复上次设置）"));
    }

    void select_protected_region(const QString &uuid) {
        auto target=source(uuid);
        if(!target||obs_source_removed(target))return;
        OBSDataAutoRelease data=keyweave_camera_settings(target);
        if(!data)return;
        Lines lines{};
        for(int i=0;i<8;++i){
            const char *k=obs_data_has_user_value(data,LineKeys[i])?LineKeys[i]:LegacyKeys[i];
            lines[i]=std::clamp(obs_data_get_double(data,k)*.01,0.,1.);
        }
        QDialog dialog(this);
        dialog.setWindowTitle(QStringLiteral("调整前景保护区边线"));
        dialog.resize(410,650);
        auto *layout=new QVBoxLayout(&dialog);
        auto *help=new QLabel(QStringLiteral("拖动上下左右四条线的圆形端点。每条线两端可分开调整；四色边线交叠的区域为保护区。"));
        help->setWordWrap(true);
        layout->addWidget(help);
        auto *preview=new ProtectPicker(lines);
        layout->addWidget(preview,1);
        auto *buttons=new QDialogButtonBox(QDialogButtonBox::Ok|QDialogButtonBox::Cancel);
        buttons->button(QDialogButtonBox::Ok)->setText(QStringLiteral("应用保护区"));
        buttons->button(QDialogButtonBox::Cancel)->setText(QStringLiteral("取消"));
        layout->addWidget(buttons);
        buttons->button(QDialogButtonBox::Ok)->setEnabled(false);
        connect(buttons,&QDialogButtonBox::accepted,&dialog,&QDialog::accept);
        connect(buttons,&QDialogButtonBox::rejected,&dialog,&QDialog::reject);
        QTimer waiter;waiter.setInterval(60);
        connect(&waiter,&QTimer::timeout,&dialog,[&]{
            uint32_t w=0,h=0;
            const auto bytes=keyweave_camera_take_preview(target,w,h);
            if(!bytes.empty()){
                preview->set_frame(QImage(bytes.data(),int(w),int(h),int(w*4),QImage::Format_RGB32).copy());
                buttons->button(QDialogButtonBox::Ok)->setEnabled(true);
                waiter.stop();
            }
        });
        QTimer::singleShot(3500,&dialog,[&]{
            if(waiter.isActive()) {
                waiter.stop();
                keyweave_camera_cancel_preview(target);
                help->setText(QStringLiteral("未收到可用的 BGRX 摄像头画面。请确认来源可见并正在采集，请确认摄像头以 SDR BGRX 输出。"));
            }
        });
        keyweave_camera_request_preview(target);waiter.start();
        const bool accepted=dialog.exec()==QDialog::Accepted;
        keyweave_camera_cancel_preview(target);
        if(!accepted||!preview->ready()||obs_source_removed(target)||boundId!=uuid)return;
        const auto ends=preview->selected();
        OBSDataAutoRelease patch=obs_data_create();
        obs_data_set_bool(patch,"protect_region",true);
        for(int i=0;i<8;++i)obs_data_set_double(patch,LineKeys[i],ends[i]*100);
        keyweave_camera_apply(target,patch);
        obs_frontend_save();
        auto bar=scroll->verticalScrollBar();
        const int y=bar->value();
        reload_controls();
        QTimer::singleShot(0,this,[bar,y]{bar->setValue(y);});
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
        keyToggle->setEnabled(bool(data));
        set_key_button(data&&obs_data_get_bool(data,"key_enabled"));
        if(!data){
            status->setText(QStringLiteral("请先在 OBS 中添加「织影摄像头」来源。"));
            return;
        }
        auto *schema=keyweave_camera_schema();
        if(obs_properties_get(schema,cyanmirror::advanced_key::Setting)){
            using cyanmirror::advanced_key::Panel;
            using namespace cyanmirror::advanced_key;
            auto *section=new QWidget(formBody);
            section->setObjectName(QStringLiteral("keyweaveAdvancedSection"));
            section->setStyleSheet(QStringLiteral(
                "QWidget#keyweaveAdvancedSection { border:1px solid palette(mid); border-radius:8px; }"
                "QPushButton[kwModule='true'] { text-align:left; padding:8px 13px; font-weight:600; "
                "background:palette(button); color:palette(button-text); border:1px solid palette(mid); border-radius:5px; }"
                "QPushButton[kwModule='true']:hover { border-color:#64a8e9; background:palette(alternate-base); }"));
            auto *stack=new QVBoxLayout(section);
            stack->setContentsMargins(12,11,12,12);stack->setSpacing(7);
            auto *title=new QLabel(QStringLiteral("专业抠像工具"));
            title->setStyleSheet(QStringLiteral("font-weight:700; padding:1px 0 4px;"));
            stack->addWidget(title);
            const auto add=[&,this](const QString &title,const char *id,Panel mode){
                auto *row=new QHBoxLayout;row->setSpacing(7);
                auto *tools=new QPushButton(title+QStringLiteral("  ›"));
                tools->setObjectName(QString::fromUtf8(id));tools->setProperty("kwModule",true);
                tools->setMinimumHeight(37);
                auto *badge=new QLabel;
                badge->setAlignment(Qt::AlignCenter);badge->setMinimumWidth(66);badge->setMinimumHeight(27);
                badge->setAccessibleName(title);
                row->addWidget(tools,1);row->addWidget(badge);stack->addLayout(row);
                const auto showState=[badge,mode](const Settings &value,bool active){
                    const int slots=int(std::count_if(value.colors.begin(),value.colors.end(),[](const auto &c){return c.on;}));
                    const bool enabled=mode==Panel::Color?slots!=0:mode==Panel::Local?value.local:value.head;
                    const auto label=!active?QStringLiteral("经典模式"):!enabled?QStringLiteral("未启用"):
                        mode==Panel::Color?QStringLiteral("已启用 %1").arg(slots):QStringLiteral("已启用");
                    badge->setText(label);
                    badge->setStyleSheet(active&&enabled?QStringLiteral(
                        "background:#185746; color:#e8fff7; border:1px solid #37a081; border-radius:6px; padding:1px 5px;"):
                        QStringLiteral("background:palette(alternate-base); color:palette(text); border:1px solid palette(mid); border-radius:6px; padding:1px 5px;"));
                };
                showState(parse(obs_data_get_string(data,Setting)),obs_data_get_bool(data,"professional_fused")&&obs_data_get_bool(data,"key_enabled"));
                connect(tools,&QPushButton::clicked,this,[this,uuid,mode,b=QPointer<QLabel>(badge),showState]{
                    auto target=source(uuid);
                    if(!target||obs_source_removed(target))return;
                    OBSDataAutoRelease current=keyweave_camera_settings(target);
                    if(!current)return;
                    if(!obs_data_get_bool(current,"professional_fused")){
                        QMessageBox::information(this,QStringLiteral("织影专业抠像"),QStringLiteral("请先在算法模型中启用专业抠像。"));
                        return;
                    }
                    auto settings=parse(obs_data_get_string(current,Setting));
                    keyweave_advanced_ui::EditorBackend backend;
                    backend.request=[&]{keyweave_camera_request_preview(target,true);};
                    backend.cancel=[&]{keyweave_camera_cancel_preview(target);};
                    backend.take=[&](uint32_t &w,uint32_t &h){return keyweave_camera_take_preview(target,w,h);};
                    const auto apply=[&](const Settings &value){
                        if(boundId!=uuid||obs_source_removed(target))return;
                        const auto json=serialize(value);
                        edit(uuid,Setting,[&](obs_data_t *d,const char *key){obs_data_set_string(d,key,json.c_str());},false);
                        if(b)showState(value,obs_data_get_bool(current,"key_enabled"));
                    };
                    keyweave_advanced_ui::edit(main,std::move(backend),settings,mode,apply);
                    obs_frontend_save();
                });
            };
            add(QStringLiteral("取色保护"),"keyweave-color-protection",Panel::Color);
            add(QStringLiteral("局部抠图"),"keyweave-local-key",Panel::Local);
            add(QStringLiteral("头部抠图"),"keyweave-head-key",Panel::Head);
            layout->addWidget(section);
            connect(keyToggle,&QPushButton::toggled,section,[this]{QTimer::singleShot(0,this,[this]{reload_controls();});});
        }
        QFormLayout *form=nullptr;
        QString currentGroup;
        for(auto *p=obs_properties_first(schema);p;obs_property_next(&p)) {
            const QByteArray key=obs_property_name(p);
            if(!obs_property_visible(p)||key=="key_enabled"||key=="reference_height"||
               key=="protect_left"||key=="protect_top"||key=="protect_right"||key=="protect_bottom")continue;
            QString group=QStringLiteral("参考图与降噪");
            if(key=="professional_fused")group=QStringLiteral("算法模型");
            else if(key.startsWith("professional_"))group=QStringLiteral("专业抠像 · 边缘与保护色");
            if(key.startsWith("spill_")||key.startsWith("multiply_")||key=="disable_spill"||
               key=="gamma"||key=="gain"||key=="saturation"||key=="constants"||key=="spillAlphaCtrlLevel"||key=="solid_color_strength")
                group=QStringLiteral("溢色与颜色");
            else if(key.startsWith("protect_"))group=QStringLiteral("前景保护区");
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
            if(key=="protect_region") {
                auto *help=new QLabel(QStringLiteral("可选的前景遮罩。四条边线交叠的区域保留原始画面，区域外按正常算法抠像。"));
                help->setWordWrap(true);
                form->addRow(help);
                auto *pick=new QPushButton(QStringLiteral("编辑四条保护边线…"));
                form->addRow(pick);
                connect(pick,&QPushButton::clicked,this,[=]{select_protected_region(uuid);});
            }
            if(key=="reference_width") {
                auto *format=new ClickEdit<QComboBox>;
                format->setObjectName(QStringLiteral("keyweave-reference-resolution"));
                format->setToolTip(QStringLiteral("仅用于无尺寸信息的 RAW 文件。PNG/JPEG 由文件自动识别，必须与摄像头画面同尺寸。"));
                const QSize current(int(obs_data_get_int(data,"reference_width")),int(obs_data_get_int(data,"reference_height")));
                const QSize supported[]={{1080,1920},{1920,1080},{720,1280},{1280,720},{1440,2560},{2560,1440},{2160,3840},{3840,2160}};
                const auto add=[&](QSize size){format->addItem(QStringLiteral("%1×%2").arg(size.width()).arg(size.height()),size);};
                for(auto size:supported)add(size);
                if(format->findData(current)<0)add(current);
                format->setCurrentIndex(format->findData(current));
                form->addRow(QStringLiteral("RAW 参考图分辨率"),format);
                connect(format,&QComboBox::activated,this,[=](int index){
                    const auto size=format->itemData(index).toSize();
                    auto selected=source(uuid);
                    if(!selected||obs_source_removed(selected))return;
                    OBSDataAutoRelease patch=obs_data_create();
                    obs_data_set_int(patch,"reference_width",size.width());
                    obs_data_set_int(patch,"reference_height",size.height());
                    keyweave_camera_apply(selected,patch);
                    obs_frontend_save();
                });
                continue;
            }
            switch(obs_property_get_type(p)) {
            case OBS_PROPERTY_BOOL: {
                auto *field=new QCheckBox(label);
                field->setEnabled(obs_property_enabled(p));
                field->setToolTip(QString::fromUtf8(obs_property_long_description(p)));
                field->setObjectName(QString::fromUtf8(key));
                field->setChecked(obs_data_get_bool(data,key));
                form->addRow(field);
                connect(field,&QCheckBox::toggled,this,[=](bool value){
                    edit(uuid,key,[=](obs_data_t *d,const char *k){obs_data_set_bool(d,k,value);});
                    if(key=="professional_fused")QTimer::singleShot(0,this,[this]{reload_controls();});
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
                auto *field=new ClickEdit<QDoubleSpinBox>;
                field->setObjectName(QString::fromUtf8(key));
                field->setRange(obs_property_float_min(p),obs_property_float_max(p));
                const auto *tip=obs_property_long_description(p);
                if(tip&&*tip)field->setToolTip(QString::fromUtf8(tip));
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
                    const auto initial=field->text().isEmpty()?QStandardPaths::writableLocation(QStandardPaths::PicturesLocation):field->text();
                    const auto path=QFileDialog::getOpenFileName(this,QStringLiteral("导入幕布参考图"),initial,filter);
                    if(guard&&!path.isEmpty()&&boundId==uuid){field->setText(path);commit();}
                });
                break;
            }
            default: break;
            }
        }
        obs_properties_destroy(schema);
        auto *reset=new QPushButton(QStringLiteral("重置所有抠像参数…"));
        reset->setObjectName(QStringLiteral("keyweave-reset-keying"));
        layout->addWidget(reset);
        connect(reset,&QPushButton::clicked,this,[=]{
            auto selected=source(uuid);
            if(!selected||obs_source_removed(selected))return;
            if(QMessageBox::question(this,QStringLiteral("重置抠像参数"),
                QStringLiteral("恢复此来源的全部抠像默认值，并清除已导入的参考图路径？已保存的校准参考图、设备和场景布局不变。"),
                QMessageBox::Yes|QMessageBox::No,QMessageBox::No)!=QMessageBox::Yes)return;
            if(boundId!=uuid||obs_source_removed(selected))return;
            keyweave_camera_reset(selected);
            obs_frontend_save();
            reload_controls();
        });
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

    static void order_camera_rows(QDialog *dialog) {
        if(!dialog->property("keyweaveCentered").toBool())return;
        for(auto *container:dialog->findChildren<QWidget*>(QStringLiteral("PropertiesContainer"))) {
            auto *form=qobject_cast<QFormLayout*>(container->layout());
            if(!form||form->rowCount()<3||container->property("keyweaveOrdered").toBool())continue;
            auto button_at=[&](int row) {
                auto *item=form->itemAt(row,QFormLayout::FieldRole);
                if(!item)item=form->itemAt(row,QFormLayout::SpanningRole);
                return item?qobject_cast<QPushButton*>(item->widget()):nullptr;
            };
            bool calibrated=false;
            for(int row=0;row<form->rowCount();++row)if(auto *b=button_at(row))
                calibrated|=b->text()==QStringLiteral("一键标定 <绿幕>");
            if(!calibrated)continue;
            container->setProperty("keyweaveOrdered",true);
            int slot=1; // The first row remains the native device selector.
            for(auto labels:{
                    QStringList{QStringLiteral("激活"),QStringLiteral("取消激活"),QStringLiteral("Activate"),QStringLiteral("Deactivate")},
                    QStringList{QStringLiteral("织影抠像 设置")},
                    QStringList{QStringLiteral("一键标定 <绿幕>")},
                    QStringList{QStringLiteral("配置视频"),QStringLiteral("Configure Video")}}) {
                for(int row=slot;row<form->rowCount();++row) {
                    auto *button=button_at(row);
                    if(!button||!labels.contains(button->text()))continue;
                    if(row!=slot) {
                        auto removed=form->takeRow(row);
                        delete removed.labelItem;
                        delete removed.fieldItem;
                        form->insertRow(slot,QString(),button);
                    }
                    ++slot;break;
                }
            }
        }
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
                            if(window&&parent&&window->isVisible()){
                                center_on_obs(window,parent);
                                order_camera_rows(window);
                            }
                        });
                        break;
                    }
            }
        }
        if(event->type()==QEvent::Show&&object->objectName()==QStringLiteral("PropertiesContainer")) {
            if(auto *widget=qobject_cast<QWidget*>(object))
                if(auto *dialog=qobject_cast<QDialog*>(widget->window());dialog&&dialog->property("keyweaveCentered").toBool())
                    QTimer::singleShot(0,dialog,[dialog]{order_camera_rows(dialog);});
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
    void focus_source(const QString &uuid) {
        refresh();
        const auto index=picker->findData(uuid);
        if(index>=0)picker->setCurrentIndex(index);
    }
    QSize sizeHint() const override {return {420,610};}
    explicit SettingsPanel(QWidget *window):main(window) {
        setObjectName(QStringLiteral("keyweave-settings-panel"));
        setMinimumSize(285,260);
        auto *layout=new QVBoxLayout(this);
        auto *version=new QLabel(QStringLiteral("当前版本  v" KEYWEAVE_VERSION));
        version->setObjectName(QStringLiteral("keyweave-plugin-version"));
        version->setAlignment(Qt::AlignRight|Qt::AlignVCenter);
        version->setStyleSheet(QStringLiteral("font-weight:600; color:palette(text); padding:2px 5px 3px;"));
        layout->addWidget(version);
        picker=new QComboBox;
        picker->setObjectName(QStringLiteral("keyweave-camera-selector"));
        auto *heading=new QLabel(QStringLiteral("摄像头来源"));
        heading->setBuddy(picker);
        layout->addWidget(heading);
        layout->addWidget(picker);
        calibrate=new QPushButton(QStringLiteral("设置标定图"));
        calibrate->setObjectName(QStringLiteral("keyweave-calibrate"));
        layout->addWidget(calibrate);
        keyToggle=new QPushButton;
        keyToggle->setCheckable(true);
        keyToggle->setObjectName(QStringLiteral("keyweave-toggle-keying"));
        layout->addWidget(keyToggle);
        connect(keyToggle,&QPushButton::toggled,this,[this](bool enabled){
            edit(boundId,"key_enabled",[=](obs_data_t *d,const char *k){obs_data_set_bool(d,k,enabled);});
            set_key_button(enabled);
        });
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
                calibration_window(main,selected);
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

void keyweave_show_settings(obs_source_t *target) {
    if(!panel||!target)return;
    auto *dock=qobject_cast<QDockWidget*>(panel->parentWidget());
    if(dock){dock->show();dock->raise();}
    panel->focus_source(QString::fromUtf8(obs_source_get_uuid(target)));
}

void keyweave_show_calibration(obs_source_t *target) {
    auto *app=static_cast<QWidget*>(obs_frontend_get_main_window());
    if(app)calibration_window(QApplication::activeWindow()?QApplication::activeWindow():app,target);
}
