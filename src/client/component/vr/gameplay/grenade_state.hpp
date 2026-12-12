#pragma once
#include "grenade_policy.hpp"
#include <algorithm>
#include <cstdint>

namespace vr::gameplay::grenades
{
	enum class phase : unsigned { stowed, safe, prepared, cooking, release_pending };
	struct state
	{
		phase stage{}; kind type{}; vr::hand holder{vr::hand::none}, puller{vr::hand::none};
		std::uint32_t weapon{};std::uint64_t revision{}, reference{};
		int fuse_ms{}, deadline{}, remaining{};
		bool spent{}, mouth_puller{};
		bool pin_busy() const noexcept
		{
			return vr::valid_hand(puller) || mouth_puller;
		}
		bool held()const noexcept{return stage!=phase::stowed;}
		bool live()const noexcept{return held() && spent;}
		bool take(kind k,std::uint32_t token,vr::hand h,std::uint64_t ref,int fuse) noexcept
		{
			if(held() || !valid(k) || !token || token>=512 || !vr::valid_hand(h) || !ref || fuse<0 || fuse>60000 ||
				(behaviors[unsigned(k)].timed ? fuse==0 : fuse!=0))return false;
			const auto rev=revision+1;*this={};revision=rev;stage=behaviors[unsigned(k)].pin_gesture?phase::safe:phase::prepared;type=k;weapon=token;holder=h;reference=ref;fuse_ms=fuse;return true;
		}
		void stow()noexcept{const auto rev=revision+1;*this={};revision=rev;}
		// Native pickup has already consumed the world missile. Its existing
		// deadline is authoritative; no chest debit, pin pull or new cook timer.
		bool take_live(kind k,std::uint32_t token,vr::hand h,std::uint64_t ref,int now,int expires)noexcept
		{
			if(!valid(k) || !behaviors[unsigned(k)].cook || now<0 || expires<=now ||
				std::int64_t(expires)-now>60000 || !take(k,token,h,ref,expires-now))return false;
			spent=true;stage=phase::cooking;deadline=expires;return true;
		}
		bool return_to_chest()noexcept
		{if(type!=kind::football || stage!=phase::prepared || spent)return false;stow();return true;}
		bool handoff(vr::hand next)noexcept
		{
			if (!held() || stage == phase::release_pending || pin_busy() || !vr::valid_hand(next) ||
			    next == holder)
				return false;
			holder=next;puller=vr::hand::none;++revision;return true;
		}
		// Caller must commit exactly one native ammunition debit first.
		bool pull_pin(bool debited)noexcept
		{
			if (stage != phase::safe || !behaviors[unsigned(type)].pin_gesture || !debited)
				return false;
			spent = true;
			stage = phase::prepared;
			puller = vr::hand::none;
			mouth_puller = false;
			return true;
		}
		bool cook(int time)noexcept
		{
			if(!behaviors[unsigned(type)].cook || stage!=phase::prepared || time<0 || time>INT32_MAX-fuse_ms)return false;
			deadline=time+fuse_ms;stage=phase::cooking;return true;
		}
		bool due(int time)const noexcept{return stage==phase::cooking && time>=deadline;}
		void release(int time)noexcept
		{
			if(stage==phase::safe){stow();return;}
			if(stage!=phase::prepared && stage!=phase::cooking)return;
			if(!behaviors[unsigned(type)].timed){remaining=deadline=0;stage=phase::release_pending;puller=vr::hand::none;return;}
			remaining=stage==phase::cooking?std::clamp(deadline-time,1,fuse_ms):fuse_ms;
			// Retain the deadline on failed spawn retries; retry must not reset a fuse.
			if(stage==phase::prepared)deadline=time<=INT32_MAX-fuse_ms?time+fuse_ms:INT32_MAX;
			stage=phase::release_pending;puller=vr::hand::none;
		}
		int fuse_at(int time)const noexcept{return !behaviors[unsigned(type)].timed?0:stage==phase::release_pending?std::clamp(deadline-time,1,fuse_ms):fuse_ms;}
	};
	class release_motion
	{
		struct point {hands::vec p{};controller_input::clock::time_point time{};};
		std::array<point,16> points{};unsigned count{};
	public:
		void reset()noexcept{count=0;}
		void sample(hands::vec p,controller_input::clock::time_point time,float units)noexcept
		{
			if(!std::isfinite(units) || units<=0){reset();return;}
			for(float x:p)if(!std::isfinite(x)){reset();return;}
			if(count && time==points[count-1].time)return;
			if(count && (time<points[count-1].time || time-points[count-1].time>std::chrono::milliseconds(250) ||
				hands::length(hands::sub(p,points[count-1].p))>units*1.5f))reset();
			if(count==points.size()){std::move(points.begin()+1,points.end(),points.begin());--count;}
			points[count++]={p,time};
		}
		hands::vec velocity(controller_input::clock::time_point now,float units)const noexcept
		{
			if(count<2 || now<points[count-1].time || now-points[count-1].time>std::chrono::milliseconds(180))return {};
			if(!std::isfinite(units) || units<=0)return {};
			const float limit=units*18.f;
			hands::vec peak_v{};float peak_speed=0.f;
			for(unsigned i=1;i<count;++i)
			{
				if(points[count-1].time-points[i].time>std::chrono::milliseconds(140))continue;
				const float dt=std::chrono::duration<float>(points[i].time-points[i-1].time).count();
				if(dt<.002f)continue;
				auto v=hands::scale(hands::sub(points[i].p,points[i-1].p),1.f/dt);
				float s=hands::length(v);
				if(s>limit){v=hands::scale(v,limit/s);s=limit;}
				if(s>peak_speed){peak_speed=s;peak_v=v;}
			}
			if(peak_speed<=1e-4f)return {};
			hands::vec recent_sum{};float recent_weight=0.f;
			for(unsigned i=1;i<count;++i)
			{
				const auto age=points[count-1].time-points[i].time;
				if(age>std::chrono::milliseconds(50))continue;
				const float dt=std::chrono::duration<float>(points[i].time-points[i-1].time).count();
				if(dt<.002f)continue;
				auto v=hands::scale(hands::sub(points[i].p,points[i-1].p),1.f/dt);
				float s=hands::length(v);
				if(s>limit){v=hands::scale(v,limit/s);s=limit;}
				if(s<peak_speed*.35f)continue;
				const float age_ms=std::chrono::duration<float,std::milli>(age).count();
				const float w=1.f+.5f*std::max(0.f,1.f-age_ms/50.f);
				recent_sum=hands::add(recent_sum,hands::scale(v,w));
				recent_weight+=w;
			}
			hands::vec recent_v{};float recent_speed=0.f;
			if(recent_weight>0.f){recent_v=hands::scale(recent_sum,1.f/recent_weight);recent_speed=hands::length(recent_v);}
			const auto peak_dir=hands::scale(peak_v,1.f/peak_speed);
			auto dir=peak_dir;
			if(recent_speed>1e-4f)
			{
				const auto recent_dir=hands::scale(recent_v,1.f/recent_speed);
				const auto blended=hands::add(hands::scale(recent_dir,.65f),hands::scale(peak_dir,.35f));
				const float bl=hands::length(blended);
				if(bl>1e-3f)dir=hands::scale(blended,1.f/bl);
			}
			const float final_speed=std::min(limit,std::max(recent_speed,peak_speed*.85f));
			return hands::scale(dir,final_speed);
		}
	};
}
