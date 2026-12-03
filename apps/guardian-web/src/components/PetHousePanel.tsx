import { useEffect, useState } from "react";
import { Coins, Heart, Home, Save, Sparkles, Utensils } from "lucide-react";
import { Badge } from "@/components/ui/badge";
import { Button } from "@/components/ui/button";
import { Card, CardContent, CardDescription, CardHeader, CardTitle } from "@/components/ui/card";
import { Input } from "@/components/ui/input";
import { Label } from "@/components/ui/label";
import { Separator } from "@/components/ui/separator";
import { apiFetch } from "@/lib/api";
import { cn } from "@/lib/utils";

export interface PetFoodSlot {
  slot: number;
  key: string;
  label: string;
  cost: number;
  hunger: number;
  happy: number;
  icon?: string;
}

export interface PetProfileData {
  student_id: string;
  species: string;
  species_cn: string;
  breed: string;
  breed_cn: string;
  breed_id: number;
  atlas_url: string;
  stage_url: string;
  pet_name: string;
  coins: number;
  hunger: number;
  happiness: number;
  level: number;
  exp: number;
  habitat_lv: number;
  habitat_name: string;
  next_habitat_cost?: number | null;
  is_runaway: boolean;
  recall_cost?: number;
  action_state?: number;
  action_state_key?: string;
  status_pill_text?: string;
  foods?: PetFoodSlot[];
}

const BREED_CATALOG: Array<{
  key: string;
  name: string;
  series: string;
  atlas: string;
}> = [
  { key: "nebula_dragon", name: "星云小龙", series: "奇幻星灵", atlas: "/guardian/assets/pets/pet_0_nebula_dragon_atlas.png" },
  { key: "cloud_puff", name: "棉花糖云", series: "奇幻星灵", atlas: "/guardian/assets/pets/pet_1_cloud_puff_atlas.png" },
  { key: "mochi_fox", name: "麻薯灵狐", series: "奇幻星灵", atlas: "/guardian/assets/pets/pet_2_mochi_fox_atlas.png" },
  { key: "capybara", name: "泡芙水豚", series: "萌趣伙伴", atlas: "/guardian/assets/pets/pet_3_capybara_atlas.png" },
  { key: "astro_penguin", name: "宇航企鹅", series: "萌趣伙伴", atlas: "/guardian/assets/pets/pet_4_astro_penguin_atlas.png" },
  { key: "chibi_rex", name: "呆萌恐龙", series: "萌趣伙伴", atlas: "/guardian/assets/pets/pet_5_chibi_rex_atlas.png" },
  { key: "volt_robo", name: "雷电机甲", series: "星际潮玩", atlas: "/guardian/assets/pets/pet_6_volt_robo_atlas.png" },
  { key: "aurora_dragon", name: "极光星龙", series: "星际潮玩", atlas: "/guardian/assets/pets/pet_7_aurora_dragon_atlas.png" },
  { key: "sakura_fox", name: "樱花灵狐", series: "星际潮玩", atlas: "/guardian/assets/pets/pet_8_sakura_fox_atlas.png" },
];

interface PetHousePanelProps {
  studentId: string;
  studentName: string;
  onToast: (msg: string, tone?: "ok" | "err") => void;
}

interface PetActionResponse {
  pet?: PetProfileData;
  fed?: boolean;
  played?: boolean;
  upgraded?: boolean;
  recalled?: boolean;
  adopted?: boolean;
  message?: string;
}

function unwrapPet(res: PetActionResponse | PetProfileData | null | undefined): PetProfileData | null {
  if (!res) return null;
  if ("pet" in res && res.pet) return res.pet;
  if ("breed" in res) return res as PetProfileData;
  return null;
}

export function PetHousePanel({ studentId, studentName, onToast }: PetHousePanelProps) {
  const [pet, setPet] = useState<PetProfileData | null>(null);
  const [loading, setLoading] = useState(false);
  const [petNameInput, setPetNameInput] = useState("");
  const [selectedBreed, setSelectedBreed] = useState("nebula_dragon");
  const [saving, setSaving] = useState(false);
  const [burstText, setBurstText] = useState("");

  // Live 4x4 sprite animation state
  const [spriteFrame, setSpriteFrame] = useState({ col: 0, row: 0, xPct: 50, dir: 1 });

  async function loadPet() {
    if (!studentId) return;
    setLoading(true);
    try {
      const res = await apiFetch<PetActionResponse>(`/v1/guardian/students/${studentId}/pet`);
      const data = unwrapPet(res);
      if (data) {
        setPet(data);
        setPetNameInput(data.pet_name || "暖暖");
        setSelectedBreed(data.breed || "nebula_dragon");
      }
    } catch (e) {
      onToast(e instanceof Error ? e.message : "加载宠物小屋失败", "err");
    } finally {
      setLoading(false);
    }
  }

  useEffect(() => {
    loadPet();
  }, [studentId]);

  useEffect(() => {
    let tick = 0;
    let xPct = 50;
    let targetX = 50;
    let dir = 1;
    let pause = 8;
    const timer = window.setInterval(() => {
      if (document.hidden) return;
      tick += 1;
      const isHungry = pet?.action_state_key === "hungry_sad";
      const isJoy = Boolean(burstText) || pet?.action_state_key === "eating_joy";
      let row = 0;
      let col = Math.floor(tick / 2) % 4;
      if (isHungry) {
        row = 3;
        col = Math.floor(tick / 3) % 4;
      } else if (isJoy) {
        row = 2;
        col = tick % 4;
      } else if (pause > 0) {
        pause -= 1;
        row = 0;
        col = Math.floor(tick / 3) % 4;
        if (pause === 0) {
          targetX = 28 + Math.random() * 44;
        }
      } else {
        const dx = targetX - xPct;
        if (Math.abs(dx) < 2) {
          pause = 10 + Math.floor(Math.random() * 10);
          row = 0;
        } else {
          dir = dx >= 0 ? 1 : -1;
          xPct += Math.sign(dx) * 2.2;
          row = 1;
          col = tick % 4;
        }
      }
      setSpriteFrame({ col, row, xPct, dir });
    }, 180);
    return () => window.clearInterval(timer);
  }, [pet?.action_state_key, burstText]);

  function triggerBurst(label: string) {
    setBurstText(label);
    window.setTimeout(() => setBurstText(""), 1600);
  }

  async function handleFeed(food: PetFoodSlot) {
    if (!studentId) return;
    try {
      const res = await apiFetch<PetActionResponse>(`/v1/guardian/students/${studentId}/pet/feed`, {
        method: "POST",
        body: JSON.stringify({ food: food.label }),
      });
      const updated = unwrapPet(res);
      if (updated) setPet(updated);
      if (res.fed === false) {
        onToast(res.message || "宠粮币不足，先完成一项作业赚取宠粮币吧", "err");
        return;
      }
      triggerBurst(`+${food.hunger} 饱食 · +${food.happy} 开心`);
      onToast(`已喂食「${food.label}」`);
    } catch (err) {
      onToast(err instanceof Error ? err.message : "喂食失败", "err");
    }
  }

  async function handlePlay() {
    if (!studentId) return;
    try {
      const res = await apiFetch<PetActionResponse>(`/v1/guardian/students/${studentId}/pet/play`, {
        method: "POST",
      });
      const updated = unwrapPet(res);
      if (updated) setPet(updated);
      if (res.played === false) {
        onToast(res.message || "互动未成功", "err");
        return;
      }
      triggerBurst("开心 +10 ♥");
      onToast(res.message || "宠物超开心！");
    } catch (err) {
      onToast(err instanceof Error ? err.message : "互动失败", "err");
    }
  }

  async function handleUpgrade() {
    if (!studentId) return;
    try {
      const res = await apiFetch<PetActionResponse>(
        `/v1/guardian/students/${studentId}/pet/upgrade`,
        { method: "POST" }
      );
      const updated = unwrapPet(res);
      if (updated) setPet(updated);
      if (res.upgraded === false) {
        onToast(res.message || "宠粮币不足，无法升级", "err");
        return;
      }
      triggerBurst(`升级到 Lv.${updated?.habitat_lv ?? ""}!`);
      onToast(res.message || `小屋已升级为「${updated?.habitat_name || ""}」`);
    } catch (err) {
      onToast(err instanceof Error ? err.message : "升级失败", "err");
    }
  }

  async function handleRecall() {
    if (!studentId) return;
    try {
      const res = await apiFetch<PetActionResponse>(
        `/v1/guardian/students/${studentId}/pet/recall`,
        { method: "POST" }
      );
      const updated = unwrapPet(res);
      if (updated) setPet(updated);
      if (res.recalled === false) {
        onToast(res.message || "宠粮币不足，无法召回", "err");
        return;
      }
      triggerBurst("欢迎回家 ♥");
      onToast(res.message || "宠物已回到温暖小窝！");
    } catch (err) {
      onToast(err instanceof Error ? err.message : "召回失败", "err");
    }
  }

  async function handleSavePet(e: React.FormEvent) {
    e.preventDefault();
    if (!studentId) return;
    setSaving(true);
    try {
      const res = await apiFetch<PetActionResponse>(`/v1/guardian/students/${studentId}/pet`, {
        method: "PATCH",
        body: JSON.stringify({
          pet_name: petNameInput.trim() || "暖暖",
          breed: selectedBreed,
        }),
      });
      const updated = unwrapPet(res);
      if (updated) setPet(updated);
      onToast("宠物档案已保存并实时同步至 Mosaico");
    } catch (err) {
      onToast(err instanceof Error ? err.message : "保存失败", "err");
    } finally {
      setSaving(false);
    }
  }

  const activeBreedMeta =
    BREED_CATALOG.find((b) => b.key === selectedBreed) || BREED_CATALOG[0];
  const stageBg = pet?.is_runaway
    ? "/guardian/assets/anime/scene_runaway_empty_nest.png"
    : pet?.stage_url || "/guardian/assets/pets/stage_lv1.png";
  const hunger = Math.max(0, Math.min(100, pet?.hunger ?? 0));
  const happiness = Math.max(0, Math.min(100, pet?.happiness ?? 0));

  return (
    <Card>
      <CardHeader className="flex-row items-center justify-between gap-3 space-y-0">
        <div className="flex flex-col gap-1">
          <CardTitle className="flex items-center gap-1.5">
            <Sparkles className="size-4 text-primary" />
            芽米宠物小屋 · {studentName}
          </CardTitle>
          <CardDescription>
            完成作业或番茄钟自动获得宠粮币，形象与状态与 Mosaico 480×480 桌宠实时同步
          </CardDescription>
        </div>
        {pet && (
          <Badge variant={pet.is_runaway ? "destructive" : "accent"}>
            {pet.status_pill_text ||
              (pet.is_runaway
                ? "离家出走中"
                : `Lv.${pet.habitat_lv ?? 1} ${pet.habitat_name || "温馨小窝"}`)}
          </Badge>
        )}
      </CardHeader>

      <CardContent>
        {loading && !pet ? (
          <div className="py-12 text-center text-sm text-muted-foreground">正在加载宠物小屋...</div>
        ) : (
          <div className="grid grid-cols-1 lg:grid-cols-[340px_1fr] gap-6 items-start">
            {/* Left: 1:1 Polaroid Live Stage */}
            <div className="flex flex-col gap-3">
              <div className="rounded-2xl border border-border bg-[#FAF8F2] p-3 shadow-sm">
                <div
                  className="relative w-full aspect-square rounded-xl overflow-hidden border border-border/70 bg-cover bg-center select-none"
                  style={{ backgroundImage: `url(${stageBg})` }}
                >
                  {/* Top HUD overlay */}
                  <div className="absolute top-2.5 inset-x-2.5 flex items-center justify-between gap-2">
                    <span className="rounded-full bg-white/90 backdrop-blur px-2.5 py-1 text-xs font-semibold text-zinc-900 shadow-xs">
                      {petNameInput || pet?.pet_name || "暖暖"} · {activeBreedMeta.name}
                    </span>
                    <span className="inline-flex items-center gap-1 rounded-full bg-amber-50/95 border border-amber-200 px-2.5 py-1 text-xs font-semibold text-amber-800 tabular-nums shadow-xs">
                      <Coins className="size-3.5 text-amber-600" />
                      {pet?.coins ?? 0}
                    </span>
                  </div>

                  {/* Burst toast */}
                  {burstText && (
                    <div className="absolute top-12 left-1/2 -translate-x-1/2 rounded-full bg-primary text-primary-foreground px-3 py-1 text-xs font-medium shadow-md animate-bounce">
                      {burstText}
                    </div>
                  )}

                  {/* Animated Pixel Sprite */}
                  {!pet?.is_runaway && (
                    <div
                      className="absolute bottom-[10%] -translate-x-1/2 transition-all duration-150"
                      style={{
                        left: `${spriteFrame.xPct}%`,
                        width: "128px",
                        height: "128px",
                      }}
                    >
                      <div
                        className="size-full"
                        style={{
                          backgroundImage: `url(${activeBreedMeta.atlas})`,
                          backgroundSize: "400% 400%",
                          backgroundPosition: `${(spriteFrame.col * 100) / 3}% ${(spriteFrame.row * 100) / 3}%`,
                          imageRendering: "pixelated",
                          transform: spriteFrame.dir < 0 ? "scaleX(-1)" : "scaleX(1)",
                        }}
                      />
                    </div>
                  )}

                  {/* Bottom habitat caption */}
                  <div className="absolute bottom-2.5 inset-x-2.5 flex items-center justify-between text-[11px]">
                    <span className="rounded-md bg-black/45 backdrop-blur px-2 py-0.5 text-white">
                      Lv.{pet?.habitat_lv ?? 1} {pet?.habitat_name || "温馨小窝"}
                    </span>
                    <span className="rounded-md bg-black/45 backdrop-blur px-2 py-0.5 text-white">
                      {activeBreedMeta.series}
                    </span>
                  </div>
                </div>

                {/* Polaroid footer stats */}
                <div className="mt-3 grid grid-cols-2 gap-3 px-1">
                  <div className="flex flex-col gap-1">
                    <div className="flex items-center justify-between text-xs">
                      <span className="text-muted-foreground">饱食度</span>
                      <span className="font-semibold tabular-nums">{hunger}%</span>
                    </div>
                    <div className="h-2 rounded-full bg-zinc-200 overflow-hidden">
                      <div
                        className="h-full rounded-full bg-emerald-500 transition-all"
                        style={{ width: `${hunger}%` }}
                      />
                    </div>
                  </div>
                  <div className="flex flex-col gap-1">
                    <div className="flex items-center justify-between text-xs">
                      <span className="text-muted-foreground">开心度</span>
                      <span className="font-semibold tabular-nums">{happiness}%</span>
                    </div>
                    <div className="h-2 rounded-full bg-zinc-200 overflow-hidden">
                      <div
                        className="h-full rounded-full bg-blue-500 transition-all"
                        style={{ width: `${happiness}%` }}
                      />
                    </div>
                  </div>
                </div>
              </div>

              {/* Action buttons */}
              <div className="flex flex-wrap gap-2">
                <Button variant="outline" size="sm" onClick={handlePlay} className="flex-1">
                  <Heart className="size-3.5 text-rose-500" />
                  摸摸玩耍
                </Button>
                {pet?.next_habitat_cost ? (
                  <Button variant="outline" size="sm" onClick={handleUpgrade} className="flex-1">
                    <Home className="size-3.5 text-primary" />
                    升级小屋 ({pet.next_habitat_cost}币)
                  </Button>
                ) : (
                  <Badge variant="success" className="px-3">
                    小屋已满级
                  </Badge>
                )}
                {pet?.is_runaway && (
                  <Button size="sm" onClick={handleRecall} className="w-full">
                    温情召回宠物 ({pet.recall_cost ?? 100} 宠粮币)
                  </Button>
                )}
              </div>
            </div>

            {/* Right: Food Shop + 9-Breed Picker */}
            <div className="flex flex-col gap-5">
              {/* Food Menu */}
              <div className="flex flex-col gap-2.5">
                <div className="flex items-center justify-between">
                  <span className="text-xs font-medium text-foreground flex items-center gap-1.5">
                    <Utensils className="size-3.5 text-primary" />
                    投喂小食（消耗宠粮币）
                  </span>
                  <span className="text-xs text-muted-foreground">
                    当前余额：<strong className="text-foreground">{pet?.coins ?? 0}</strong> 枚
                  </span>
                </div>
                <div className="grid grid-cols-1 sm:grid-cols-3 gap-2.5">
                  {(pet?.foods || []).map((food) => (
                    <button
                      key={food.key}
                      type="button"
                      onClick={() => handleFeed(food)}
                      disabled={(pet?.coins ?? 0) < food.cost || pet?.is_runaway}
                      className="flex flex-col gap-1 rounded-lg border border-border bg-card p-3 text-left transition-colors hover:border-primary/60 hover:bg-accent/40 disabled:opacity-50 disabled:cursor-not-allowed cursor-pointer"
                    >
                      <div className="flex items-center justify-between gap-1">
                        <span className="text-sm font-medium">{food.label}</span>
                        <Badge variant="secondary" className="tabular-nums">
                          {food.cost}币
                        </Badge>
                      </div>
                      <span className="text-[11px] text-muted-foreground">
                        饱食 +{food.hunger} · 开心 +{food.happy}
                      </span>
                    </button>
                  ))}
                </div>
              </div>

              <Separator />

              {/* 9-Breed Visual Grid + Name Save */}
              <form onSubmit={handleSavePet} className="flex flex-col gap-4">
                <div className="flex flex-col gap-2">
                  <Label>选择桌宠形象（点击实时预览，3系列 × 9款）</Label>
                  <div className="grid grid-cols-3 gap-2">
                    {BREED_CATALOG.map((b) => {
                      const active = selectedBreed === b.key;
                      return (
                        <button
                          key={b.key}
                          type="button"
                          onClick={() => setSelectedBreed(b.key)}
                          className={cn(
                            "flex items-center gap-2 rounded-lg border p-2 text-left transition-all cursor-pointer",
                            active
                              ? "border-primary bg-accent/60 ring-1 ring-primary/30"
                              : "border-border bg-card hover:bg-secondary/60"
                          )}
                        >
                          <div
                            className="size-9 shrink-0 rounded-md bg-zinc-50 border border-border/60"
                            style={{
                              backgroundImage: `url(${b.atlas})`,
                              backgroundSize: "400% 400%",
                              backgroundPosition: "0% 0%",
                              imageRendering: "pixelated",
                            }}
                          />
                          <div className="flex flex-col min-w-0">
                            <span className="text-xs font-medium truncate">{b.name}</span>
                            <span className="text-[10px] text-muted-foreground truncate">
                              {b.series}
                            </span>
                          </div>
                        </button>
                      );
                    })}
                  </div>
                </div>

                <div className="flex flex-wrap items-end gap-3">
                  <div className="flex flex-col gap-1.5 flex-1 min-w-[180px]">
                    <Label htmlFor="pet-name-input">宠物昵称</Label>
                    <Input
                      id="pet-name-input"
                      value={petNameInput}
                      onChange={(e) => setPetNameInput(e.target.value)}
                      placeholder="例如：暖暖"
                      maxLength={20}
                    />
                  </div>
                  <Button type="submit" disabled={saving}>
                    <Save className="size-3.5" />
                    {saving ? "同步中..." : "保存并同步到 Mosaico"}
                  </Button>
                </div>
              </form>
            </div>
          </div>
        )}
      </CardContent>
    </Card>
  );
}
