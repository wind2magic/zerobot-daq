/**
 * 品牌标记：单色机器人面罩徽标。
 *
 * - 32×32 视窗，按 size 等比缩放；24–30px 下仍能读出脸、眼、颊三层结构。
 * - 图形为自绘几何，不引用现成商标。
 * - 单色 currentColor + fillRule=evenodd：亮底、暗底都能直接用，镂空处透出背景。
 * - aria-hidden 与 focusable=false：装饰图形不进无障碍树，也不占 Tab 序列。
 */

const kEmblem =
  // 面罩外轮廓：宽额、收颊、尖下巴。
  "M4,6.5 L9.5,3.2 L16,5.0 L22.5,3.2 L28,6.5 L28,17.5 " +
  "L22.5,24.5 L16,28.8 L9.5,24.5 L4,17.5 Z " +
  // 额心凹口（V 形小缺口）
  "M14.8,6.9 L17.2,6.9 L16,9.0 Z " +
  // 双眼：向内下倾斜的棱形开孔
  "M6.4,10.0 L13.2,10.9 L12.9,13.8 L6.2,12.9 Z " +
  "M25.6,10.0 L18.8,10.9 L19.1,13.8 L25.8,12.9 Z " +
  // 双颊通风口（每侧两道）
  "M5.4,15.2 L10.9,15.9 L10.8,17.4 L5.2,16.7 Z " +
  "M6.2,18.4 L11.5,18.9 L11.3,20.4 L6.0,19.9 Z " +
  "M26.6,15.2 L21.1,15.9 L21.2,17.4 L26.8,16.7 Z " +
  "M25.8,18.4 L20.5,18.9 L20.7,20.4 L26.0,19.9 Z " +
  // 下巴口槽
  "M15.1,22.0 L16.9,22.0 L16.9,26.0 L15.1,26.0 Z";

/**
 * 渲染品牌徽标。
 *
 * Props 要点：
 * - size：边长（px），默认 24，同时决定 width 与 height。
 * - className：外部布局类名；颜色取 CSS 的 color，不接受颜色 prop。
 */
export function BrandMark({ size = 24, className }: { size?: number; className?: string }) {
  return (
    <svg
      width={size}
      height={size}
      viewBox="0 0 32 32"
      fill="currentColor"
      fillRule="evenodd"
      className={className}
      aria-hidden="true"
      focusable="false"
    >
      <path d={kEmblem} />
    </svg>
  );
}
