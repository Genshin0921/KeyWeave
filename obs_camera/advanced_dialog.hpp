#pragma once
#include "advanced_key.hpp"
#include "calibration_editor.hpp"
#include <QColorDialog>
#include <QDialogButtonBox>
#include <QDoubleSpinBox>
#include <QCheckBox>
#include <QFormLayout>
#include <QPolygonF>
#include <QSignalBlocker>

namespace keyweave_advanced_ui {
using namespace cyanmirror::advanced_key;
struct EditorBackend {
    std::function<void()> request,cancel;
    std::function<keyweave_calibration::Pixels(uint32_t&,uint32_t&)> take;
};
class Frame final:public QWidget {
    QImage image;
    int dragging=-1;
    QRect picture()const{
        const auto s=image.size().scaled(size(),Qt::KeepAspectRatio);
        return QRect((width()-s.width())/2,(height()-s.height())/2,s.width(),s.height());
    }
    QPointF screen(Pt p)const{
        auto r=picture();return {r.x()+p[0]*r.width(),r.y()+p[1]*r.height()};
    }
    Pt normalized(QPointF p)const{
        auto r=picture();return {float(std::clamp((p.x()-r.x())/r.width(),0.,1.)),float(std::clamp((p.y()-r.y())/r.height(),0.,1.))};
    }
    void paintEvent(QPaintEvent*)override{
        QPainter p(this);p.fillRect(rect(),palette().brush(QPalette::Dark));
        if(image.isNull()){p.setPen(palette().color(QPalette::Text));p.drawText(rect(),Qt::AlignCenter,QStringLiteral("等待来源原始画面…"));return;}
        p.drawImage(picture(),image);
        if(!points||points->size()<3)return;
        p.setRenderHint(QPainter::Antialiasing);
        QPolygonF poly;
        for(const auto &v:*points)poly<<screen(v);
        p.setPen(QPen(QColor(255,35,33),2));p.setBrush(QColor(255,20,20,73));p.drawPolygon(poly);
        p.setBrush(QColor(255,38,35));for(auto v:poly)p.drawEllipse(v,5,5);
    }
    void mousePressEvent(QMouseEvent *event)override{
        if(image.isNull()||!picture().contains(event->position().toPoint()))return;
        const auto pos=event->position();
        if(points){
            auto &v=*points;
            const auto distance=[](QPointF off){return QPointF::dotProduct(off,off);};
            for(size_t i=0;i<v.size();++i)if(distance(screen(v[i])-pos)<100.){
                if(event->button()==Qt::RightButton&&v.size()>3){v.erase(v.begin()+i);update();if(changed)changed();}
                if(event->button()==Qt::LeftButton)dragging=int(i);
                return;
            }
            if(event->button()!=Qt::LeftButton||v.size()>=MaxVertices)return;
            double best=100.;size_t edge=v.size();
            for(size_t i=0;i<v.size();++i){
                const auto a=screen(v[i]),span=screen(v[(i+1)%v.size()])-a;
                const auto len2=distance(span);if(len2<1)continue;
                const auto t=std::clamp(QPointF::dotProduct(pos-a,span)/len2,0.,1.);
                const auto d=distance(pos-a-span*t);
                if(d<best){best=d;edge=i;}
            }
            if(edge<v.size()){
                dragging=int(edge+1);v.insert(v.begin()+dragging,normalized(pos));update();if(changed)changed();
            }
        } else if(sample&&event->button()==Qt::LeftButton) {
            const auto p=normalized(pos);
            const int x=std::clamp(int(image.width()*p[0]),0,image.width()-1),
                y=std::clamp(int(image.height()*p[1]),0,image.height()-1);
            int r=0,g=0,b=0,n=0;
            for(int j=std::max(0,y-3);j<=std::min(image.height()-1,y+3);++j)
                for(int i=std::max(0,x-3);i<=std::min(image.width()-1,x+3);++i){
                    const auto c=image.pixel(i,j);r+=qRed(c);g+=qGreen(c);b+=qBlue(c);++n;
                }
            sample(QColor(r/n,g/n,b/n));
        }
    }
    void mouseMoveEvent(QMouseEvent *event)override{
        if(points&&dragging>=0){(*points)[size_t(dragging)]=normalized(event->position());update();if(changed)changed();}
    }
    void mouseReleaseEvent(QMouseEvent*)override{dragging=-1;}
public:
    std::vector<Pt> *points=nullptr;
    std::function<void(QColor)> sample;
    std::function<void()> changed;
    Frame(){setMinimumSize(235,320);setCursor(Qt::CrossCursor);}
    void show_frame(const keyweave_calibration::Pixels &b,uint32_t w,uint32_t h){
        if(w&&h&&b.size()==size_t(w)*h*4){image=QImage(b.data(),int(w),int(h),int(w*4),QImage::Format_RGB32).copy();update();}
    }
};
inline std::vector<Pt> default_polygon(){return {{.18f,.16f},{.82f,.16f},{.82f,.84f},{.18f,.84f}};}
inline int snapshot_dialog(QDialog &dialog,Frame *frame,EditorBackend &b){
    QTimer poll;poll.setInterval(100);
    QObject::connect(&poll,&QTimer::timeout,&dialog,[&]{
        uint32_t w=0,h=0;auto pixels=b.take(w,h);
        if(!pixels.empty()){frame->show_frame(pixels,w,h);poll.stop();}
    });
    b.request();poll.start();
    const int result=dialog.exec();
    b.cancel();return result;
}
inline void decorate(QDialog &d,QVBoxLayout *layout,const QString &text){
    d.setModal(true);
    layout->setContentsMargins(18,16,18,16);layout->setSpacing(14);
    auto *hint=new QLabel(text);
    hint->setWordWrap(true);
    hint->setStyleSheet(QStringLiteral("color: palette(midlight); padding: 2px 0 7px;"));
    layout->addWidget(hint);
}
inline void close_bar(QVBoxLayout *layout,QDialog &d){
    auto *row=new QHBoxLayout;
    row->addStretch();
    auto *close=new QPushButton(QStringLiteral("关闭"));
    close->setMinimumSize(90,32);
    QObject::connect(close,&QPushButton::clicked,&d,&QDialog::close);
    row->addWidget(close);layout->addLayout(row);
}
inline void edit_polygon(QWidget *parent,EditorBackend &b,std::vector<Pt> &vertices,const std::function<void()> &changed){
    QDialog d(parent);d.setWindowTitle(QStringLiteral("遮罩设置"));d.resize(610,760);
    auto *column=new QVBoxLayout(&d);
    decorate(d,column,QStringLiteral("实时生效 · 拖动红色顶点调整，拖动红边添加顶点，右键顶点删除。"));
    auto *frame=new Frame;column->addWidget(frame,1);
    if(vertices.size()<3){vertices=default_polygon();changed();}
    frame->points=&vertices;frame->changed=changed;
    auto *reset=new QPushButton(QStringLiteral("复位遮罩"));
    column->addWidget(reset,0,Qt::AlignLeft);
    QObject::connect(reset,&QPushButton::clicked,&d,[&]{vertices=default_polygon();frame->update();changed();});
    close_bar(column,d);snapshot_dialog(d,frame,b);
}
inline void select_color(QWidget *parent,EditorBackend &b,ColorSlot &slot,std::vector<Pt> &vertices,const std::function<void()> &changed){
    QDialog d(parent);d.setWindowTitle(QStringLiteral("选择保护颜色"));d.resize(570,680);
    auto *column=new QVBoxLayout(&d);
    decorate(d,column,QStringLiteral("实时生效 · 点击原画取色，或打开色盘手动选色。"));
    auto *frame=new Frame;column->addWidget(frame,1);
    auto *form=new QFormLayout;column->addLayout(form);
    auto *manual=new QPushButton(QColor::fromRgb(slot.rgb).name().toUpper());
    manual->setMinimumHeight(32);
    auto setColor=[&](QColor c){if(!c.isValid())return;slot.rgb=c.rgb()&0xffffff;slot.on=true;manual->setText(c.name().toUpper());changed();};
    frame->sample=setColor;
    QObject::connect(manual,&QPushButton::clicked,&d,[&]{
        QColorDialog picker(QColor::fromRgb(slot.rgb),&d);
        picker.setWindowTitle(QStringLiteral("手动选择保护颜色"));
        picker.setOptions(QColorDialog::DontUseNativeDialog|QColorDialog::NoButtons);
        QObject::connect(&picker,&QColorDialog::currentColorChanged,&d,setColor);
        picker.exec();
    });
    form->addRow(QStringLiteral("当前颜色"),manual);
    auto number=[&](const QString &text,float initial){
        auto *n=new QDoubleSpinBox;n->setRange(.005,.25);n->setDecimals(3);n->setSingleStep(.01);n->setValue(initial);
        form->addRow(text,n);return n;
    };
    auto *tolerance=number(QStringLiteral("颜色容差"),slot.tolerance),*soft=number(QStringLiteral("平滑度"),slot.softness);
    QObject::connect(tolerance,&QDoubleSpinBox::valueChanged,&d,[&](double n){slot.tolerance=float(n);changed();});
    QObject::connect(soft,&QDoubleSpinBox::valueChanged,&d,[&](double n){slot.softness=float(n);changed();});
    auto *limited=new QCheckBox(QStringLiteral("仅在设置范围内保护"));limited->setChecked(slot.limited);
    auto *region=new QPushButton(QStringLiteral("编辑保护范围"));
    region->setMinimumHeight(32);
    form->addRow(limited,region);
    QObject::connect(limited,&QCheckBox::toggled,&d,[&](bool on){
        slot.limited=on;if(on&&vertices.size()<3)vertices=default_polygon();changed();
    });
    QObject::connect(region,&QPushButton::clicked,&d,[&]{limited->setChecked(true);edit_polygon(&d,b,vertices,changed);});
    close_bar(column,d);snapshot_dialog(d,frame,b);
}
inline bool edit(QWidget *parent,EditorBackend b,Settings &s,Panel mode,const std::function<void(const Settings&)> &apply={}) {
    QDialog d(parent);
    const bool color=mode==Panel::Color, head=mode==Panel::Head;
    d.setWindowTitle(color?QStringLiteral("取色保护"):head?QStringLiteral("头部抠图"):QStringLiteral("局部抠图"));
    d.resize(560,color?280:420);
    auto *column=new QVBoxLayout(&d);
    decorate(d,column,QStringLiteral("实时生效 · 关闭窗口会保留当前设置。"));
    auto *form=new QFormLayout;form->setVerticalSpacing(10);column->addLayout(form);
    QTimer throttle;throttle.setSingleShot(true);throttle.setInterval(24);
    const auto publish=[&]{if(apply)apply(s);};
    QObject::connect(&throttle,&QTimer::timeout,&d,publish);
    const auto changed=[&]{if(!throttle.isActive())throttle.start();};
    if(color){
        std::array<QCheckBox*,3> enabled{};
        for(size_t i=0;i<s.colors.size();++i){
            auto *row=new QHBoxLayout;
            auto *sw=new QCheckBox(QStringLiteral("开启"));enabled[i]=sw;sw->setChecked(s.colors[i].on);
            auto *button=new QPushButton(QStringLiteral("选择颜色"));
            button->setMinimumHeight(35);
            button->setMinimumWidth(190);
            QObject::connect(sw,&QCheckBox::toggled,&d,[&,i](bool on){s.colors[i].on=on;changed();});
            auto update=[&,button,i]{
                const auto color=QColor::fromRgb(s.colors[i].rgb).name().toUpper();
                button->setText(QStringLiteral("选择颜色 · %1").arg(color));
                button->setStyleSheet(QStringLiteral("border-left: 10px solid %1;").arg(color));
            };
            update();row->addWidget(sw);row->addWidget(button);row->addStretch();
            form->addRow(QStringLiteral("取色保护%1").arg(i+1),row);
            QObject::connect(button,&QPushButton::clicked,&d,[&,i,sw,update]{
                select_color(&d,b,s.colors[i],s.vertices,[&]{sw->setChecked(s.colors[i].on);update();changed();});
            });
        }
        close_bar(column,d);d.exec();
        if(throttle.isActive()){throttle.stop();publish();}
        return true;
    }
    auto *on=new QCheckBox(QStringLiteral("开启"));on->setChecked(head?s.head:s.local);
    auto *row=new QHBoxLayout;row->addWidget(on);
    if(!head){
        auto *region=new QPushButton(QStringLiteral("设置遮罩"));
        QObject::connect(region,&QPushButton::clicked,&d,[&]{edit_polygon(&d,b,s.vertices,changed);});
        region->setMinimumHeight(32);row->addWidget(region);
    }
    row->addStretch();form->addRow(head?QStringLiteral("头部抠图"):QStringLiteral("局部抠图"),row);
    auto &t=head?s.headKey:s.localKey;
    auto slider=[&](const QString &text,double initial,int max,int precision){
        auto *line=new QHBoxLayout;
        auto *number=new QDoubleSpinBox;number->setDecimals(precision);number->setMinimumWidth(80);
        const int scale=precision?100:1;
        number->setRange(0,double(max)/scale);number->setSingleStep(1./scale);number->setValue(initial);
        auto *bar=new QSlider(Qt::Horizontal);bar->setRange(0,max);bar->setValue(int(std::round(initial*scale)));
        QObject::connect(number,&QDoubleSpinBox::valueChanged,&d,[=](double a){QSignalBlocker lock(bar);bar->setValue(int(std::round(a*scale)));});
        QObject::connect(bar,&QSlider::valueChanged,&d,[=](int a){number->setValue(double(a)/scale);});
        line->addWidget(number);line->addWidget(bar,1);form->addRow(text,line);return number;
    };
    auto *feather=slider(QStringLiteral("羽化"),t.feather,120,0);
    auto *red=slider(QStringLiteral("红色权重"),t.red,100,2);
    auto *blue=slider(QStringLiteral("蓝绿权重"),t.blue,100,2);
    auto *low=slider(QStringLiteral("低切"),t.low,99,2);
    auto *high=slider(QStringLiteral("高切"),t.high,100,2);
    QDoubleSpinBox *side=nullptr,*top=nullptr,*bottom=nullptr;
    if(head){
        side=slider(QStringLiteral("左右额外扩展"),s.headSide,100,0);
        top=slider(QStringLiteral("向上额外扩展"),s.headTop,100,0);
        bottom=slider(QStringLiteral("向下额外扩展"),s.headBottom,100,0);
        for(auto *control:{side,top,bottom})control->setSuffix(QStringLiteral(" %"));
    }
    auto *mask=new QCheckBox(QStringLiteral("显示遮罩"));mask->setChecked(head?s.headMask:s.localMask);
    auto *rectangle=new QCheckBox(QStringLiteral("显示矩形"));rectangle->setChecked(s.headBox);
    auto *spill=new QCheckBox(QStringLiteral("头部溢色"));spill->setChecked(s.headSpill);
    auto *edge=new QCheckBox(QStringLiteral("保持边缘缩放"));edge->setChecked(s.keepEdge);
    if(head){
        auto *options=new QHBoxLayout;options->addWidget(spill);options->addWidget(edge);options->addStretch();
        form->addRow(QStringLiteral("其他设置"),options);
    }
    auto *debug=new QHBoxLayout;debug->addWidget(mask);if(head)debug->addWidget(rectangle);
    auto *reset=new QPushButton(QStringLiteral("复位"));
    debug->addWidget(reset);debug->addStretch();
    form->addRow(QStringLiteral("调试辅助"),debug);
    QObject::connect(reset,&QPushButton::clicked,&d,[&]{
        feather->setValue(11);red->setValue(.5);blue->setValue(.5);low->setValue(0);high->setValue(1);
        mask->setChecked(false);rectangle->setChecked(false);spill->setChecked(false);edge->setChecked(false);
        if(head){side->setValue(10);top->setValue(0);bottom->setValue(0);}
    });
    const auto collect=[&]{
        t={float(red->value()),float(blue->value()),float(low->value()),
            float(std::max(high->value(),low->value()+.01)),int(feather->value())};
        if(head){s.head=on->isChecked();s.headBox=rectangle->isChecked();s.headMask=mask->isChecked();
            s.headSpill=spill->isChecked();s.keepEdge=edge->isChecked();
            s.headSide=int(side->value());s.headTop=int(top->value());s.headBottom=int(bottom->value());}
        else {s.local=on->isChecked();s.localMask=mask->isChecked();if(s.local&&s.vertices.size()<3)s.vertices=default_polygon();}
    };
    const auto update=[&]{collect();changed();};
    for(auto *n:{feather,red,blue,low,high,side,top,bottom})
        if(n)QObject::connect(n,&QDoubleSpinBox::valueChanged,&d,[&](double){update();});
    for(auto *box:{on,mask,rectangle,spill,edge})
        QObject::connect(box,&QCheckBox::toggled,&d,[&](bool){update();});
    close_bar(column,d);d.exec();
    if(throttle.isActive()){throttle.stop();publish();}
    return true;
}
}
