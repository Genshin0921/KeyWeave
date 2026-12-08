#pragma once
#include "calibration_editor.hpp"
#include <QPolygonF>
#include <array>
#include <QPushButton>
#include <QTimer>
namespace keyweave_protection {
using Lines=std::array<double,8>;
constexpr const char *LineKeys[]{"protect_tl","protect_tr","protect_bl","protect_br","protect_lt","protect_lb","protect_rt","protect_rb"};
constexpr const char *LegacyKeys[]{"protect_top","protect_top","protect_bottom","protect_bottom","protect_left","protect_left","protect_right","protect_right"};

class ProtectPicker final : public QWidget {
    QImage frame;
    Lines lines;
    int handle=-1;
    QRectF picture() const {
        if(frame.isNull())return {};
        auto sz=frame.size().scaled(size(),Qt::KeepAspectRatio);
        return QRectF(QPointF((width()-sz.width())*.5,(height()-sz.height())*.5),QSizeF(sz));
    }
    QPointF endpoint(int i) const {
        if(i<4)return {double(i%2),lines[i]};
        return {lines[i],double(i%2)};
    }
    static QPointF lerp(QPointF a,QPointF b,double t){return a+(b-a)*t;}
    static double side(QPointF p,QPointF a,QPointF b) {
        return (b.x()-a.x())*(p.y()-a.y())-(b.y()-a.y())*(p.x()-a.x());
    }
    QPolygonF outline() const {
        QPolygonF poly{QPointF(0,0),QPointF(1,0),QPointF(1,1),QPointF(0,1)};
        for(int i=0;i<8;i+=2) {
            const bool reverse=i==2||i==4;
            const auto a=endpoint(i+int(reverse)),b=endpoint(i+int(!reverse));
            QPolygonF next;
            for(int j=0;j<poly.size();++j){
                auto p=poly[j],q=poly[(j+1)%poly.size()];
                auto d=side(p,a,b),e=side(q,a,b);
                if(d>=0)next<<p;
                if((d>=0)!=(e>=0))next<<lerp(p,q,d/(d-e));
            }
            poly=std::move(next);
        }
        return poly;
    }
    QPointF map(QPointF p) const {
        auto r=picture();return {r.left()+p.x()*r.width(),r.top()+p.y()*r.height()};
    }
    void adjust(QPointF p) {
        auto r=picture();
        const bool horiz=handle<4;
        const double position=horiz?(p.y()-r.y())/r.height():(p.x()-r.x())/r.width();
        const bool earlier=handle<2||(handle>=4&&handle<6);
        const double previous=lines[handle],other=lines[handle+(earlier?2:-2)];
        constexpr double gap=.003;
        lines[handle]=earlier?std::clamp(position,0.,std::max(0.,other-gap)):
                              std::clamp(position,std::min(1.,other+gap),1.);
        if(outline().size()<3)lines[handle]=previous;
        update();
    }
    void paintEvent(QPaintEvent *) override {
        QPainter pen(this);
        pen.fillRect(rect(),palette().brush(QPalette::Dark));
        if(frame.isNull()){
            pen.setPen(palette().color(QPalette::Text));
            pen.drawText(rect(),Qt::AlignCenter|Qt::TextWordWrap,QStringLiteral("正在等待摄像头原始画面…"));
            return;
        }
        pen.setRenderHint(QPainter::SmoothPixmapTransform,true);
        pen.setRenderHint(QPainter::Antialiasing,true);
        pen.drawImage(picture(),frame);
        QPolygonF area;
        for(auto p:outline())area<<map(p);
        pen.setPen(Qt::NoPen);
        pen.setBrush(QColor(72,219,255,48));
        pen.drawPolygon(area);
        const QColor tones[]{QColor("#4fe1ff"),QColor("#f8be58"),QColor("#92eb77"),QColor("#ef91ff")};
        for(int i=0;i<8;i+=2){
            pen.setPen(QPen(tones[i/2],1.7));
            pen.drawLine(map(endpoint(i)),map(endpoint(i+1)));
            pen.setBrush(tones[i/2]);
            for(int j=i;j<i+2;++j)pen.drawEllipse(map(endpoint(j)),j==handle?7:5,j==handle?7:5);
        }
    }
    void mousePressEvent(QMouseEvent *e) override {
        if(e->button()!=Qt::LeftButton||frame.isNull())return;
        double best=16*16;
        for(int i=0;i<8;++i) {
            auto delta=map(endpoint(i))-e->position();
            auto distance=QPointF::dotProduct(delta,delta);
            if(distance<best){best=distance;handle=i;}
        }
        if(handle>=0)adjust(e->position());
    }
    void mouseMoveEvent(QMouseEvent *e) override {if(handle>=0)adjust(e->position());}
    void mouseReleaseEvent(QMouseEvent *e) override {
        if(handle<0||e->button()!=Qt::LeftButton)return;
        adjust(e->position());handle=-1;update();
    }
public:
    explicit ProtectPicker(Lines start):lines(start){setMinimumSize(220,240);setCursor(Qt::CrossCursor);}
    void set_frame(const QImage &image){frame=image;update();}
    const Lines &selected() const{return lines;}
    bool ready() const{return !frame.isNull()&&outline().size()>=3;}
};

template<class Request,class Take,class Cancel,class Apply>
void edit(QWidget *parent,const Lines &start,Request request,Take take,Cancel cancel,Apply apply) {
    QDialog dialog(parent);dialog.resize(410,650);
    dialog.setWindowTitle(QStringLiteral("调整前景保护区边线"));
    auto *layout=new QVBoxLayout(&dialog);
    auto *help=new QLabel(QStringLiteral("拖动上下左右四条线的端点。交叠区域为保护区。"));
    help->setWordWrap(true);layout->addWidget(help);
    auto *preview=new ProtectPicker(start);layout->addWidget(preview,1);
    auto *applyButton=new QPushButton(QStringLiteral("保存保护区"));
    applyButton->setEnabled(false);layout->addWidget(applyButton);
    QObject::connect(applyButton,&QPushButton::clicked,&dialog,[&]{
        if(preview->ready()){apply(preview->selected());dialog.accept();}
    });
    QTimer poll;poll.setInterval(100);
    QObject::connect(&poll,&QTimer::timeout,&dialog,[&]{
        const auto pixels=take();
        if(pixels.size()!=size_t(empty_calibration::width)*empty_calibration::height*4)return;
        preview->set_frame(QImage(pixels.data(),empty_calibration::width,empty_calibration::height,
            empty_calibration::width*4,QImage::Format_RGB32).copy());
        applyButton->setEnabled(true);poll.stop();
    });
    QTimer::singleShot(4000,&dialog,[&]{
        if(!preview->ready())help->setText(QStringLiteral("未收到原画，请确认滤镜上游来源正在显示。"));
    });
    request();poll.start();dialog.exec();cancel();
}
}
