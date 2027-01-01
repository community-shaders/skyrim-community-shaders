#include "GrassClump.h"

#include <algorithm>
#include <array>
#include <cmath>
#include <limits>
#include <map>
#include <numeric>
#include <optional>
#include <span>
#include <tuple>
#include <utility>

namespace GrassClump
{
	namespace
	{
		using namespace DirectX;

		// One connected piece of a clump, usually a flat strip.
		using Card = Mesh;

		constexpr size_t kMinKeptCards = 2;
		constexpr float kKeptVertexShare = 1.0f / 3.0f;
		// Room for two flat cards however small the clump is.
		constexpr float kMinKeptVertices = 8.0f;
		constexpr float kMaxWiden = 2.2f;
		constexpr float kMaxTaller = 1.12f;
		// Missing coverage shows more than a change in color or light.
		constexpr float kMissingWeight = 32.0f;
		// Beyond this difference from an average view the clump stays whole.
		constexpr float kMaxDifference = 1.0f;
		// Keeps rounding from repeating the same swaps.
		constexpr float kMinGain = 1e-3f;
		// Typical distance of a strip's vertices from its flat card, in units.
		constexpr float kFlatError = 12.0f;
		// Share of its texture rectangle a strip must cover to become a card.
		constexpr float kMinTextureFill = 0.75f;
		constexpr int kSampleSteps = 24;
		constexpr size_t kAzimuths = 8;
		constexpr std::array kElevations{ 0.1f, 0.5f };
		constexpr size_t kViews = kAzimuths * kElevations.size();

		// What a card shows from one direction; color and light sum over area.
		struct View
		{
			float area = 0.0f;
			float up = 0.0f;
			std::array<float, 3> color{};
		};

		using Look = std::array<View, kViews>;

		void Add(Look& sum, const Look& look, float sign = 1.0f) noexcept
		{
			for (size_t v = 0; v < kViews; ++v) {
				sum[v].area += sign * look[v].area;
				sum[v].up += sign * look[v].up;
				for (size_t c = 0; c < 3; ++c)
					sum[v].color[c] += sign * look[v].color[c];
			}
		}

		float TotalArea(const Look& look) noexcept
		{
			return std::accumulate(look.begin(), look.end(), 0.0f, [](float sum, const View& view) { return sum + view.area; });
		}

		XMVECTOR XM_CALLCONV TriangleArea(FXMVECTOR first, FXMVECTOR second, FXMVECTOR third) noexcept
		{
			return XMVectorScale(XMVector3Cross(XMVectorSubtract(second, first), XMVectorSubtract(third, first)), 0.5f);
		}

		// The normal of a triangle, as long as the triangle is large.
		XMVECTOR AreaNormal(const Card& card, size_t index) noexcept
		{
			const auto corner = [&](size_t i) { return XMLoadFloat3(&card.vertices[card.indices[index + i]].position); };
			return TriangleArea(corner(0), corner(1), corner(2));
		}

		XMVECTOR AreaNormal(const Card& card) noexcept
		{
			auto sum = XMVectorZero();
			for (size_t i = 0; i < card.indices.size(); i += 3)
				sum = XMVectorAdd(sum, AreaNormal(card, i));
			return sum;
		}

		// The linear color, or false where the texel is cut out.
		bool Sample(const Texture& texture, float u, float v, std::array<float, 3>& color) noexcept
		{
			const auto index = [&](float value, uint32_t size) {
				const float inside = texture.wrap ? value - std::floor(value) : std::clamp(value, 0.0f, 1.0f);
				return std::min(static_cast<uint32_t>(inside * static_cast<float>(size)), size - 1);
			};
			const size_t row = index(v, texture.height);
			const auto* texel = &texture.texels[(row * texture.width + index(u, texture.width)) * 4];
			if (static_cast<float>(texel[3]) / 255.0f < texture.alphaRef)
				return false;
			for (size_t c = 0; c < 3; ++c)
				color[c] = std::pow(static_cast<float>(texel[c]) / 255.0f, 2.2f);
			return true;
		}

		std::array<XMFLOAT3, kViews> ViewDirections() noexcept
		{
			std::array<XMFLOAT3, kViews> out;
			for (size_t v = 0; v < kViews; ++v) {
				const float azimuth = XM_2PI * static_cast<float>(v / kElevations.size()) / static_cast<float>(kAzimuths);
				const float elevation = kElevations[v % kElevations.size()];
				out[v] = { std::cos(azimuth) * std::cos(elevation), std::sin(azimuth) * std::cos(elevation), std::sin(elevation) };
			}
			return out;
		}

		Look Measure(const Card& card, const Texture& texture) noexcept
		{
			static const auto directions = ViewDirections();
			Look out{};
			for (size_t t = 0; t < card.indices.size(); t += 3) {
				const auto uv = [&](size_t i) { return XMLoadFloat2(&card.vertices[card.indices[t + i]].uv); };
				const auto edgeU = XMVectorSubtract(uv(1), uv(0));
				const auto edgeV = XMVectorSubtract(uv(2), uv(0));
				int tested = 0;
				int kept = 0;
				std::array<float, 3> color{};
				for (int i = 0; i < kSampleSteps; ++i) {
					for (int j = 0; i + j < kSampleSteps; ++j) {
						const float u = (static_cast<float>(i) + 0.33f) / kSampleSteps;
						const float v = (static_cast<float>(j) + 0.33f) / kSampleSteps;
						const auto at = XMVectorAdd(uv(0), XMVectorAdd(XMVectorScale(edgeU, u), XMVectorScale(edgeV, v)));
						++tested;
						std::array<float, 3> texel;
						if (!Sample(texture, XMVectorGetX(at), XMVectorGetY(at), texel))
							continue;
						++kept;
						for (size_t c = 0; c < 3; ++c)
							color[c] += texel[c];
					}
				}
				const auto normal = AreaNormal(card, t);
				const float size = XMVectorGetX(XMVector3Length(normal));
				if (!kept || size <= 0.0f)
					continue;
				const float share = static_cast<float>(kept) / static_cast<float>(tested);
				for (size_t v = 0; v < kViews; ++v) {
					const float facing = XMVectorGetX(XMVector3Dot(normal, XMLoadFloat3(&directions[v])));
					const float area = std::abs(facing) * share;
					out[v].area += area;
					// The pixel shader turns the normal toward the camera.
					out[v].up += area * std::copysign(1.0f, facing) * XMVectorGetZ(normal) / size;
					for (size_t c = 0; c < 3; ++c)
						out[v].color[c] += area * color[c] / static_cast<float>(kept);
				}
			}
			return out;
		}

		// Replaces a nearly flat strip with the rectangle of its texture.
		void Flatten(Card& card)
		{
			if (card.indices.size() <= 6)
				return;
			const float count = static_cast<float>(card.vertices.size());
			auto low = XMVectorReplicate(std::numeric_limits<float>::max());
			auto high = XMVectorNegate(low);
			auto uvMean = XMVectorZero();
			auto positionMean = XMVectorZero();
			for (const auto& vertex : card.vertices) {
				const auto uv = XMLoadFloat2(&vertex.uv);
				low = XMVectorMin(low, uv);
				high = XMVectorMax(high, uv);
				uvMean = XMVectorAdd(uvMean, XMVectorScale(uv, 1.0f / count));
				positionMean = XMVectorAdd(positionMean, XMVectorScale(XMLoadFloat3(&vertex.position), 1.0f / count));
			}
			float filled = 0.0f;
			for (size_t t = 0; t < card.indices.size(); t += 3) {
				const auto uv = [&](size_t i) { return XMLoadFloat2(&card.vertices[card.indices[t + i]].uv); };
				filled += XMVectorGetX(XMVector3Length(TriangleArea(uv(0), uv(1), uv(2))));
			}
			const auto extent = XMVectorSubtract(high, low);
			if (filled < kMinTextureFill * XMVectorGetX(extent) * XMVectorGetY(extent))
				return;

			// Least squares: how position changes along each texture axis.
			float uu = 0.0f, uv = 0.0f, vv = 0.0f;
			auto uPosition = XMVectorZero();
			auto vPosition = XMVectorZero();
			for (const auto& vertex : card.vertices) {
				const auto offset = XMVectorSubtract(XMLoadFloat2(&vertex.uv), uvMean);
				const auto position = XMVectorSubtract(XMLoadFloat3(&vertex.position), positionMean);
				const float u = XMVectorGetX(offset);
				const float v = XMVectorGetY(offset);
				uu += u * u;
				uv += u * v;
				vv += v * v;
				uPosition = XMVectorAdd(uPosition, XMVectorScale(position, u));
				vPosition = XMVectorAdd(vPosition, XMVectorScale(position, v));
			}
			const float determinant = uu * vv - uv * uv;
			if (determinant <= 1e-6f * uu * vv)
				return;
			const auto alongU = XMVectorScale(XMVectorSubtract(XMVectorScale(uPosition, vv), XMVectorScale(vPosition, uv)), 1.0f / determinant);
			const auto alongV = XMVectorScale(XMVectorSubtract(XMVectorScale(vPosition, uu), XMVectorScale(uPosition, uv)), 1.0f / determinant);
			const auto place = [&](const XMFLOAT2& corner) {
				const auto offset = XMVectorSubtract(XMLoadFloat2(&corner), uvMean);
				return XMVectorAdd(positionMean, XMVectorAdd(XMVectorScale(alongU, XMVectorGetX(offset)), XMVectorScale(alongV, XMVectorGetY(offset))));
			};
			float error = 0.0f;
			for (const auto& vertex : card.vertices)
				error += XMVectorGetX(XMVector3LengthSq(XMVectorSubtract(place(vertex.uv), XMLoadFloat3(&vertex.position))));
			if (error > kFlatError * kFlatError * count)
				return;

			XMFLOAT2 lo, hi;
			XMStoreFloat2(&lo, low);
			XMStoreFloat2(&hi, high);
			Card quad;
			for (const auto& corner : { lo, XMFLOAT2{ hi.x, lo.y }, XMFLOAT2{ lo.x, hi.y }, hi }) {
				const auto nearest = std::ranges::min_element(card.vertices, {}, [&](const Vertex& vertex) {
					return std::hypot(vertex.uv.x - corner.x, vertex.uv.y - corner.y);
				});
				auto& vertex = quad.vertices.emplace_back(Vertex{ .position = {}, .uv = corner, .source = nearest->source });
				XMStoreFloat3(&vertex.position, place(corner));
			}
			quad.indices = { 0, 1, 2, 2, 1, 3 };
			// The front must stay the front, or the card lights from behind.
			if (XMVectorGetX(XMVector3Dot(AreaNormal(quad), AreaNormal(card))) < 0.0f)
				quad.indices = { 0, 2, 1, 2, 3, 1 };
			card = std::move(quad);
		}

		// Widens along the ground and grows up from the lowest point.
		void Widen(Card& card, float factor) noexcept
		{
			const float taller = std::min(std::pow(factor, 0.25f), kMaxTaller);
			const float wider = factor / taller;
			const float count = static_cast<float>(card.vertices.size());
			float x = 0.0f, y = 0.0f, bottom = std::numeric_limits<float>::max();
			for (const auto& vertex : card.vertices) {
				x += vertex.position.x / count;
				y += vertex.position.y / count;
				bottom = std::min(bottom, vertex.position.z);
			}
			float xx = 0.0f, xy = 0.0f, yy = 0.0f;
			for (const auto& vertex : card.vertices) {
				const float dx = vertex.position.x - x;
				const float dy = vertex.position.y - y;
				xx += dx * dx;
				xy += dx * dy;
				yy += dy * dy;
			}
			// The ground direction the card is longest in.
			const float angle = 0.5f * std::atan2(2.0f * xy, xx - yy);
			const float axisX = std::cos(angle);
			const float axisY = std::sin(angle);
			for (auto& vertex : card.vertices) {
				const float along = (vertex.position.x - x) * axisX + (vertex.position.y - y) * axisY;
				vertex.position.x += along * (wider - 1.0f) * axisX;
				vertex.position.y += along * (wider - 1.0f) * axisY;
				vertex.position.z = bottom + (vertex.position.z - bottom) * taller;
			}
		}

		std::vector<Card> SplitCards(const Mesh& clump)
		{
			std::vector<uint32_t> parents(clump.vertices.size());
			const auto root = [&](uint32_t vertex) {
				while (parents[vertex] != vertex)
					vertex = parents[vertex] = parents[parents[vertex]];
				return vertex;
			};
			// Texture seams duplicate vertices, so equal positions connect.
			std::map<std::tuple<float, float, float>, uint32_t> places;
			for (uint32_t i = 0; i < parents.size(); ++i) {
				const auto& position = clump.vertices[i].position;
				parents[i] = places.try_emplace({ position.x, position.y, position.z }, i).first->second;
			}
			for (size_t t = 0; t < clump.indices.size(); t += 3) {
				for (size_t i = 1; i < 3; ++i)
					parents[root(clump.indices[t + i])] = root(clump.indices[t]);
			}

			std::vector<Card> cards;
			std::map<uint32_t, size_t> slots;
			std::map<uint16_t, uint16_t> locals;
			for (const auto index : clump.indices) {
				const auto slot = slots.try_emplace(root(index), cards.size()).first->second;
				if (slot == cards.size())
					cards.emplace_back();
				auto& card = cards[slot];
				const auto [local, added] = locals.try_emplace(index, static_cast<uint16_t>(card.vertices.size()));
				if (added)
					card.vertices.push_back(clump.vertices[index]);
				card.indices.push_back(local->second);
			}
			return cards;
		}

		// How far the kept cards look from the whole clump; 0 is identical.
		float Difference(const Look& full, const Look& kept, float widen) noexcept
		{
			constexpr float kMinArea = 1e-4f;
			constexpr float kMinColor = 0.02f;
			float sum = 0.0f;
			for (size_t v = 0; v < kViews; ++v) {
				const float fullArea = std::max(full[v].area, kMinArea);
				const float keptArea = std::max(kept[v].area, kMinArea);
				float color = 0.0f;
				for (size_t c = 0; c < 3; ++c) {
					const float wanted = full[v].color[c] / fullArea;
					color = std::max(color, std::abs(kept[v].color[c] / keptArea - wanted) / std::max(wanted, kMinColor));
				}
				sum += std::abs(keptArea * widen / fullArea - 1.0f) + std::abs(kept[v].up / keptArea - full[v].up / fullArea) + color;
			}
			return sum;
		}

		struct Candidate
		{
			Look look;
			size_t vertices;
		};

		struct Choice
		{
			std::vector<bool> kept;
			float widen = 1.0f;
		};

		// Takes the best single add, removal or swap until none helps.
		Choice Choose(const Look& full, std::span<const Candidate> cards, float budget)
		{
			struct Move
			{
				std::optional<size_t> add;
				std::optional<size_t> remove;
			};

			const float fullArea = TotalArea(full);
			const auto widening = [&](const Look& look) {
				return std::clamp(fullArea / std::max(TotalArea(look), std::numeric_limits<float>::min()), 1.0f, kMaxWiden);
			};
			// The share of the clump that widening cannot win back.
			const auto missing = [&](const Look& look) { return std::max(1.0f - TotalArea(look) * kMaxWiden / fullArea, 0.0f); };

			Choice out{ .kept = std::vector<bool>(cards.size()) };
			Look look{};
			size_t vertices = 0;
			size_t count = 0;
			float difference = std::numeric_limits<float>::max();
			while (true) {
				Move best;
				// Too few cards look flat from some side, so take the best add regardless.
				float bestDifference = count < kMinKeptCards ? std::numeric_limits<float>::max() : difference - kMinGain;
				const auto consider = [&](const Move& move) {
					const size_t used = vertices + (move.add ? cards[*move.add].vertices : 0) - (move.remove ? cards[*move.remove].vertices : 0);
					if (static_cast<float>(used) > budget)
						return;
					Look next = look;
					if (move.add)
						Add(next, cards[*move.add].look);
					if (move.remove)
						Add(next, cards[*move.remove].look, -1.0f);
					if (const float result = Difference(full, next, widening(next)) + kMissingWeight * missing(next); result < bestDifference) {
						bestDifference = result;
						best = move;
					}
				};
				for (size_t i = 0; i < cards.size(); ++i) {
					if (!out.kept[i])
						consider({ .add = i, .remove = {} });
					else if (count > kMinKeptCards)
						consider({ .add = {}, .remove = i });
				}
				// Swaps cost the square of the card count, so they come last.
				if (count >= kMinKeptCards && !best.add && !best.remove) {
					for (size_t i = 0; i < cards.size(); ++i) {
						for (size_t j = 0; j < cards.size(); ++j) {
							if (!out.kept[i] && out.kept[j])
								consider({ .add = i, .remove = j });
						}
					}
				}
				if (!best.add && !best.remove)
					break;
				if (best.add) {
					Add(look, cards[*best.add].look);
					vertices += cards[*best.add].vertices;
					out.kept[*best.add] = true;
					++count;
				}
				if (best.remove) {
					Add(look, cards[*best.remove].look, -1.0f);
					vertices -= cards[*best.remove].vertices;
					out.kept[*best.remove] = false;
					--count;
				}
				difference = bestDifference;
			}
			if (count < kMinKeptCards || difference > kMaxDifference * kViews)
				return {};
			out.widen = widening(look);
			return out;
		}
	}

	Mesh Simplify(const Mesh& clump, const Texture& texture)
	{
		auto cards = SplitCards(clump);
		if (texture.texels.empty() || cards.size() <= kMinKeptCards)
			return {};
		Look full{};
		std::vector<Candidate> candidates;
		size_t vertices = 0;
		for (auto& card : cards) {
			vertices += card.vertices.size();
			Add(full, Measure(card, texture));
			Flatten(card);
			candidates.push_back({ .look = Measure(card, texture), .vertices = card.vertices.size() });
		}
		if (TotalArea(full) <= 0.0f)
			return {};

		const float budget = std::max(static_cast<float>(vertices) * kKeptVertexShare + 2.0f, kMinKeptVertices);
		const auto [kept, widen] = Choose(full, candidates, budget);

		Mesh out;
		for (size_t i = 0; i < kept.size(); ++i) {
			if (!kept[i])
				continue;
			auto& card = cards[i];
			Widen(card, widen);
			const auto base = out.vertices.size();
			out.vertices.insert(out.vertices.end(), card.vertices.begin(), card.vertices.end());
			for (const auto index : card.indices)
				out.indices.push_back(static_cast<uint16_t>(base + index));
		}
		return out;
	}
}
