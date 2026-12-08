#pragma once
#include "empty_calibration.h"
#include <QtCore/qglobal.h>
#if defined(_MSC_VER) && _MSC_VER >= 1950 && QT_VERSION < QT_VERSION_CHECK(6, 6, 0)
#undef QT_MAKE_CHECKED_ARRAY_ITERATOR
#undef QT_MAKE_UNCHECKED_ARRAY_ITERATOR
#define QT_MAKE_CHECKED_ARRAY_ITERATOR(x,n) (x)
#define QT_MAKE_UNCHECKED_ARRAY_ITERATOR(x) (x)
#endif
#include <QDialog>
#include <QHBoxLayout>
#include <QVBoxLayout>
#include <QLabel>
#include <QSlider>
#include <QPushButton>
#include <QRadioButton>
#include <QImage>
#include <QPainter>
#include <QMouseEvent>
#include <QTimer>
#include <QTransform>
#include <QScreen>
#include <functional>
#include <future>
#include <chrono>
#include <algorithm>
#include <string>
#include <utility>

namespace keyweave_calibration {
using ec_screen=empty_calibration::Screen;
using Pixels=std::vector<uint8_t>;
using Plate=std::vector<float>;
struct Backend {
    std::function<void()> request,cancel;
    std::function<Pixels()> take;
    std::function<std::string(const Plate&)> commit;
    // 0: publication in progress; 1: applied; -1: failed.
    std::function<int()> publication;
    ec_screen screen=ec_screen::Green;
    int samplingMs=125;
};
class CalibrationPreview final : public QWidget {
    QImage image,mask;
    QPoint sample{-1,-1},previous{-1,-1};
    int turn=0,radius=30;
    bool pick=false,brush=true;
    QRect picture() const {
        const QSize orig=image.size();
        const QSize shape=turn%2?QSize(orig.height(),orig.width()):orig;
        const auto sz=shape.scaled(QSize(std::max(1,width()-28),std::max(1,height()-28)),Qt::KeepAspectRatio);
        return QRect(QPoint((width()-sz.width())/2,(height()-sz.height())/2),sz);
    }
    QPoint to_source(QPoint p) const {
        const QRect r=picture();
        if(image.isNull()||!r.contains(p))return {-1,-1};
        const int w=image.width(),h=image.height();
        const int x=(p.x()-r.x())*(turn%2?h:w)/r.width(),y=(p.y()-r.y())*(turn%2?w:h)/r.height();
        switch(turn){case 1:return {y,h-1-x};case 2:return {w-1-x,h-1-y};case 3:return {w-1-y,x};}
        return {x,y};
    }
    QPoint to_screen(QPoint p) const {
        const auto r=picture();
        const int w=image.width(),h=image.height();
        const QPoint q=turn==1?QPoint(h-1-p.y(),p.x()):turn==2?QPoint(w-1-p.x(),h-1-p.y())
            :turn==3?QPoint(p.y(),w-1-p.x()):p;
        return {r.x()+q.x()*r.width()/(turn%2?h:w),r.y()+q.y()*r.height()/(turn%2?w:h)};
    }
    void draw_stroke(QPoint a,QPoint b) {
        if(mask.isNull()){mask=QImage(image.size(),QImage::Format_ARGB32_Premultiplied);mask.fill(Qt::transparent);}
        QPainter p(&mask);
        const QColor color(0,0,0,255);
        p.setCompositionMode(QPainter::CompositionMode_Source);
        if(a==b){p.setPen(Qt::NoPen);p.setBrush(color);p.drawEllipse(b,radius,radius);}
        else {p.setPen(QPen(color,2*radius,Qt::SolidLine,Qt::RoundCap));p.drawLine(a,b);}
        update();
    }
    void paintEvent(QPaintEvent *) override {
        QPainter p(this);
        p.fillRect(rect(),palette().brush(QPalette::Dark));
        if(image.isNull()){
            p.setPen(palette().color(QPalette::Text));
            p.drawText(rect(),Qt::AlignCenter,QStringLiteral("正在等待原始画面…"));
            return;
        }
        const QTransform rotation=QTransform().rotate(turn*90);
        const auto r=picture();
        p.setRenderHint(QPainter::SmoothPixmapTransform,true);
        p.drawImage(r,turn?image.transformed(rotation):image);
        if(brush&&!mask.isNull())p.drawImage(r,turn?mask.transformed(rotation):mask);
        if(pick&&sample.x()>=0){
            const auto pos=to_screen(sample);
            p.setPen(QPen(Qt::white,2));p.drawEllipse(pos,7,7);
            p.setPen(QPen(Qt::black,1));p.drawEllipse(pos,8,8);
        }
    }
    void mousePressEvent(QMouseEvent *event) override {
        const auto p=to_source(event->position().toPoint());
        if(p.x()<0||event->button()!=Qt::LeftButton||(!pick&&!brush))return;
        if(onEdit)onEdit();
        if(pick){sample=p;update();if(onPick)onPick();}
        else {previous=p;draw_stroke(p,p);}
    }
    void mouseMoveEvent(QMouseEvent *event) override {
        if(previous.x()<0)return;
        const auto p=to_source(event->position().toPoint());
        if(p.x()>=0){draw_stroke(previous,p);previous=p;}
        else previous={-1,-1};
    }
    void mouseReleaseEvent(QMouseEvent *) override {previous={-1,-1};}
public:
    std::function<void()> onPick,onEdit;
    CalibrationPreview(){setMinimumSize(240,290);}
    void set_frame(const QImage &v){image=v;update();}
    void set_mode(bool value,bool paint){pick=value;brush=paint;setCursor(pick||brush?Qt::CrossCursor:Qt::ArrowCursor);update();}
    void set_radius(int value){radius=value;}
    void rotate(){turn=(turn+1)%4;update();}
    void clear_marks(){previous={-1,-1};mask={};update();}
    void reset(){turn=0;sample={-1,-1};previous={-1,-1};mask={};update();}
    QPoint selection() const{return sample;}
    std::vector<uint8_t> exclusions() const {
        if(mask.isNull())return {};
        std::vector<uint8_t> result(size_t(mask.width())*mask.height());
        for(int y=0;y<mask.height();++y){
            auto *row=reinterpret_cast<const QRgb*>(mask.constScanLine(y));
            for(int x=0;x<mask.width();++x)result[size_t(y)*mask.width()+x]=qAlpha(row[x])!=0;
        }
        return result;
    }
};

inline void edit(QWidget *parent,Backend backend) {
    QDialog dialog(parent);
    dialog.setWindowTitle(QStringLiteral("织影 · 设置标定图"));
    dialog.resize(730,900);
    if(parent&&parent->screen()) {
        const auto a=parent->screen()->availableGeometry();
        dialog.resize(std::min(730,a.width()-24),std::min(900,a.height()-70));
    }
    auto *layout=new QVBoxLayout(&dialog);
    auto *modes=new QHBoxLayout;
    modes->addWidget(new QLabel(QStringLiteral("选择标定方式：")));
    auto *empty=new QRadioButton(QStringLiteral("纯幕布空镜"));
    auto *subject=new QRadioButton(QStringLiteral("画面中有人物或道具"));
    auto *pick=new QRadioButton(QStringLiteral("取色模式"));
    for(auto *b:{empty,subject,pick})modes->addWidget(b);
    subject->setChecked(true);modes->addStretch();layout->addLayout(modes);
    auto *preview=new CalibrationPreview;
    layout->addWidget(preview,1);
    auto *message=new QLabel;
    message->setWordWrap(true);layout->addWidget(message);
    auto *actions=new QHBoxLayout;
    auto *compute=new QPushButton(QStringLiteral("设置"));
    auto *commit=new QPushButton(QStringLiteral("应用此参考图"));
    auto *radius=new QSlider(Qt::Horizontal);
    radius->setRange(8,100);radius->setValue(30);radius->setMaximumWidth(90);
    auto *rotate=new QPushButton(QStringLiteral("旋转"));
    auto *reset=new QPushButton(QStringLiteral("清除笔迹"));
    auto *restart=new QPushButton(QStringLiteral("返回原画"));
    actions->addWidget(compute);actions->addWidget(commit);actions->addStretch();
    actions->addWidget(new QLabel(QStringLiteral("画笔辅助：")));
    actions->addWidget(radius);actions->addWidget(rotate);actions->addWidget(reset);actions->addWidget(restart);
    layout->addLayout(actions);
    Pixels frame;
    Plate candidate;
    std::future<Plate> job;
    QTimer live,progress;
    live.setInterval(backend.samplingMs);progress.setInterval(80);
    bool frozen=false,publishing=false;
    auto refresh=[&]{
        const bool editing=!candidate.empty(), busy=job.valid()||publishing, raw=!frame.empty();
        preview->set_mode(!editing&&!busy&&pick->isChecked(),editing&&!busy);
        compute->setEnabled(!busy&&(editing||(raw&&(!pick->isChecked()||preview->selection().x()>=0))));
        commit->setEnabled(editing&&!busy);radius->setEnabled(editing&&!busy);
        reset->setEnabled(editing&&!busy);restart->setEnabled(!busy&&(editing||frozen));
        rotate->setEnabled(!busy&&(editing||raw));
        for(auto *button:{empty,subject,pick})button->setEnabled(!busy&&!editing);
        compute->setText(editing?QStringLiteral("修复涂黑区域"):QStringLiteral("设置"));
    };
    auto display=[&](const Pixels &v){
        if(v.size()==size_t(empty_calibration::width)*empty_calibration::height*4)
            preview->set_frame(QImage(v.data(),int(empty_calibration::width),int(empty_calibration::height),
                int(empty_calibration::width*4),QImage::Format_RGB32).copy());
    };
    auto info=[&]{
        message->setText(!candidate.empty()
            ?QStringLiteral("当前为候选参考图。涂黑发丝残影后点「修复涂黑区域」，可重复；确认后点「应用此参考图」。")
            :QStringLiteral("当前为摄像头/来源原画。选好方式后点「设置」生成候选参考图；取色模式请先点干净幕布。"));
    };
    preview->onEdit=[&]{if(candidate.empty()){frozen=true;backend.cancel();}refresh();};
    preview->onPick=refresh;
    for(auto *button:{empty,subject,pick})QObject::connect(button,&QRadioButton::toggled,&dialog,[&](bool on){if(on)refresh();});
    QObject::connect(radius,&QSlider::valueChanged,preview,&CalibrationPreview::set_radius);
    QObject::connect(rotate,&QPushButton::clicked,preview,&CalibrationPreview::rotate);
    QObject::connect(reset,&QPushButton::clicked,&dialog,[&]{preview->clear_marks();info();});
    QObject::connect(restart,&QPushButton::clicked,&dialog,[&]{
        candidate.clear();frame.clear();preview->reset();preview->set_frame({});
        frozen=false;backend.request();info();refresh();
    });
    QObject::connect(&live,&QTimer::timeout,&dialog,[&]{
        if(frozen||job.valid()||publishing)return;
        auto v=backend.take();
        if(v.empty()){backend.request();return;}
        frame=std::move(v);display(frame);refresh();backend.request();
    });
    QTimer::singleShot(4500,&dialog,[&]{if(frame.empty()&&candidate.empty()&&!job.valid())
        message->setText(QStringLiteral("未收到可标定画面。请确认来源正在显示，输入为 1080×1920 SDR 原画。"));});
    QObject::connect(compute,&QPushButton::clicked,&dialog,[&]{
        using M=empty_calibration::Mode;
        const auto pos=preview->selection();
        const auto mode=empty->isChecked()?M::Empty:pick->isChecked()?M::Pick:M::Subject;
        try {
            if(candidate.empty()){
                if(frame.empty())return;
                job=std::async(std::launch::async,[v=frame,mode,screen=backend.screen,pos]{
                    return empty_calibration::from_preview(v,mode,screen,uint32_t(pos.x()),uint32_t(pos.y()),nullptr);
                });
            }else{
                auto marks=preview->exclusions();
                if(marks.empty()){message->setText(QStringLiteral("先在候选参考图上涂黑要修复的位置。"));return;}
                job=std::async(std::launch::async,[v=candidate,marks=std::move(marks),screen=backend.screen]{
                    return empty_calibration::repair(v,marks,screen);
                });
            }
            frozen=true;backend.cancel();refresh();
            message->setText(QStringLiteral("正在计算候选参考图……"));
        }catch(const std::exception &){message->setText(QStringLiteral("无法启动标定计算。"));}
    });
    QObject::connect(commit,&QPushButton::clicked,&dialog,[&]{
        if(candidate.empty()||job.valid()||publishing)return;
        const auto error=backend.commit(candidate);
        if(!error.empty()){message->setText(QString::fromUtf8(error.c_str()));return;}
        publishing=true;refresh();message->setText(QStringLiteral("正在应用参考图……"));
    });
    QObject::connect(&progress,&QTimer::timeout,&dialog,[&]{
        if(publishing){
            const int state=backend.publication();
            if(state==1){dialog.accept();return;}
            if(state<0){publishing=false;refresh();message->setText(QStringLiteral("未应用新参考图，原参考图保持不变。"));}
        }
        if(!job.valid()||job.wait_for(std::chrono::seconds(0))!=std::future_status::ready)return;
        try{
            auto result=job.get();
            auto rgb=empty_calibration::preview_bgrx(result);
            candidate=std::move(result);
            preview->clear_marks();display(rgb);info();
        }catch(const std::exception &){
            message->setText(QStringLiteral("生成或修复失败；原参考图未修改。可重新取景或缩小涂抹范围。"));
        }
        refresh();
    });
    refresh();info();backend.request();live.start();progress.start();
    dialog.exec();
    backend.cancel();
}
}
